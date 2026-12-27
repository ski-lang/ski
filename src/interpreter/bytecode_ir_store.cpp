#include "bytecode_ir_store.h"

#include "modfile.h"
#include "sha256.h"
#include "thread_transfer_codec.h"
#include "valuetype.h"

#include "std_fingerprint.inc"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <random>
#include <string>
#include <unordered_set>

namespace ski {
namespace bc {
namespace store {

namespace {

constexpr char kMagic[] = {'S', 'K', 'I', 'B', 'C', '\0'};
constexpr std::uint32_t kKnownFlags = kFlagStripSource;
constexpr std::uint32_t kMaxSections = 64;

std::string endian_marker() {
    const std::uint16_t probe = 1;
    return *reinterpret_cast<const std::uint8_t *>(&probe) == 1 ? "le"
                                                               : "be";
}

/* Enabled std features change which modules are embedded and which builtins
 * are registered, so artifacts must not be shared across feature profiles. */
std::string feature_marker() {
    std::string marker;
#ifdef SKI_ENABLE_FFI
    marker += "|ffi";
#endif
#ifdef SKI_ENABLE_DB
    marker += "|db";
#endif
#ifdef SKI_ENABLE_TLS
    marker += "|tls";
#endif
#ifdef SKI_ENABLE_NET
    marker += "|net";
#endif
#ifdef SKI_ENABLE_HTTP
    marker += "|http";
#endif
#ifdef SKI_ENABLE_HTTP_SERVER
    marker += "|http_server";
#endif
#ifdef SKI_ENABLE_WEBSOCKET
    marker += "|websocket";
#endif
#ifdef SKI_ENABLE_THREADS
    marker += "|threads";
#endif
#ifdef SKI_ENABLE_PROCESS
    marker += "|process";
#endif
#ifdef SKI_ENABLE_TENSOR
    marker += "|tensor";
#endif
#ifdef SKI_ENABLE_CACHE
    marker += "|cache";
#endif
#ifdef SKI_ENABLE_KV
    marker += "|kv";
#endif
    return marker;
}

std::uint32_t digest_u32(const std::string &data) {
    const std::string digest = ski_sha256_bytes(data);
    std::uint32_t value = 0;
    std::memcpy(&value, digest.data(), sizeof(value));
    return value;
}

bool fail(std::string &error, const char *message) {
    error = message;
    return false;
}

bool known_section(std::uint32_t id) {
    return id >= (std::uint32_t)Section::Strings &&
           id <= (std::uint32_t)Section::SourceMap;
}

} // namespace

bool parse_cache_mode(const char *text, cache_mode &mode) {
    if (!text || !*text || std::strcmp(text, "off") == 0 ||
        std::strcmp(text, "0") == 0) {
        mode = cache_mode::off;
        return true;
    }
    if (std::strcmp(text, "read") == 0) {
        mode = cache_mode::read;
        return true;
    }
    if (std::strcmp(text, "readwrite") == 0 ||
        std::strcmp(text, "write") == 0 ||
        std::strcmp(text, "1") == 0 || std::strcmp(text, "on") == 0) {
        mode = cache_mode::readwrite;
        return true;
    }
    return false;
}

cache_mode current_cache_mode() {
    static const cache_mode mode = [] {
        cache_mode parsed = cache_mode::off;
        parse_cache_mode(std::getenv("SKI_BC_CACHE"), parsed);
        return parsed;
    }();
    return mode;
}

runtime_profile current_runtime_profile() {
    /* The profile is a build-time constant: compute the hashes once. */
    static const runtime_profile cached = [] {
        runtime_profile profile;
        profile.platform_key = ski::modfile::native_platform_key();

        std::string abi = "ski-bc-abi";
        abi += "|v=" + std::to_string(kRuntimeAbiVersion);
        abi += "|ptr=" + std::to_string(sizeof(void *));
        abi += "|value=" + std::to_string(sizeof(struct value_t));
        abi += "|endian=" + endian_marker();
        abi += "|features=" + feature_marker();
        abi += "|platform=" + profile.platform_key;
        profile.runtime_abi_hash = digest_u32(abi);

        std::string compiler = "ski-bc-compiler";
#if defined(__clang__)
        compiler += "|clang=" + std::to_string(__clang_major__) + "." +
                    std::to_string(__clang_minor__) + "." +
                    std::to_string(__clang_patchlevel__);
#elif defined(__GNUC__)
        compiler += "|gcc=" + std::to_string(__GNUC__) + "." +
                    std::to_string(__GNUC_MINOR__) + "." +
                    std::to_string(__GNUC_PATCHLEVEL__);
#elif defined(_MSC_VER)
        compiler += "|msvc=" + std::to_string(_MSC_VER);
#endif
        compiler += "|cxx=" + std::to_string(__cplusplus);
        profile.compiler_hash = digest_u32(compiler);
        profile.std_hash = kStdFingerprint;
        return profile;
    }();
    return cached;
}

uint32_t std_fingerprint() { return kStdFingerprint; }

void apply_runtime_profile(artifact_header &header) {
    const runtime_profile profile = current_runtime_profile();
    header.runtime_abi_hash = profile.runtime_abi_hash;
    header.compiler_hash = profile.compiler_hash;
    header.std_hash = profile.std_hash;
    header.platform_key = profile.platform_key;
    header.bytecode_ir_codec_version = kProtoAbiVersion;
}

bool fingerprint_matches(const artifact_header &header,
                         const artifact_header &expected) {
    return header.format_version == expected.format_version &&
           header.runtime_abi_hash == expected.runtime_abi_hash &&
           header.bytecode_ir_codec_version == expected.bytecode_ir_codec_version &&
           header.typecheck_mode == expected.typecheck_mode &&
           header.std_hash == expected.std_hash &&
           header.compiler_hash == expected.compiler_hash &&
           (expected.platform_key.empty() ||
            header.platform_key == expected.platform_key) &&
           (expected.dep_closure_hash == 0 ||
            header.dep_closure_hash == expected.dep_closure_hash) &&
           (expected.build_id == 0 ||
            header.build_id == expected.build_id);
}

bool image_fingerprint_matches(const artifact_header &header,
                               const artifact_header &expected) {
    /* .skim images are platform independent: the BytecodeIr payload is portable,
     * so only the container format and the supported BytecodeIr ABI range
     * decide compatibility.  Pointer width, endianness, compiler, platform,
     * typecheck mode, build id and std_fingerprint (diagnostic metadata; the
     * image carries its own compiled std modules) must not reject an image. */
    if (header.format_version != expected.format_version)
        return false;
    return proto_abi_version_compat(header.bytecode_ir_codec_version) ==
           compat_result::Ok;
}

std::string artifact_key(const artifact_header &header) {
    std::string material = "skibc-key";
    auto add = [&](const char *name, const std::string &value) {
        material += '|';
        material += name;
        material += '=';
        material += std::to_string(value.size());
        material += ':';
        material += value;
    };
    add("format", std::to_string(header.format_version));
    add("abi", std::to_string(header.runtime_abi_hash));
    add("ir", std::to_string(header.bytecode_ir_codec_version));
    add("mode", std::to_string(header.typecheck_mode));
    add("build", std::to_string(header.build_id));
    add("deps", std::to_string(header.dep_closure_hash));
    add("std", std::to_string(header.std_hash));
    add("compiler", std::to_string(header.compiler_hash));
    add("platform", header.platform_key);
    return ski_hex_encode(ski_sha256_bytes(material));
}

std::string artifact_path(const std::string &module_path,
                          const std::string &version,
                          const std::string &key) {
    std::filesystem::path path(ski::modfile::cache_dir());
    path /= "bc";
    if (!module_path.empty())
        path /= std::filesystem::path(module_path);
    path /= version.empty() ? std::string("dev") : version;
    path /= key + ".skibc";
    return path.string();
}

bool encode_artifact(
    const artifact_header &header,
    const std::vector<std::pair<Section, std::string>> &sections,
    std::string &output, std::string &error) {
    output.clear();
    error.clear();
    if (sections.size() > kMaxSections)
        return fail(error, "too many bytecode cache sections");
    if ((header.flags & ~kKnownFlags) != 0)
        return fail(error, "unknown bytecode cache flags");

    const std::size_t fixed_header =
        6 + 2 + 2 + 4 + 4 + 4 + 4 + 8 + 4 + 4 + 4 + 4 +
        header.platform_key.size() + 4;
    const std::size_t header_size = fixed_header + sections.size() * 12;
    if (header_size > std::numeric_limits<std::uint16_t>::max())
        return fail(error, "bytecode cache header is too large");

    std::vector<section_entry> table;
    table.reserve(sections.size());
    std::size_t offset = header_size;
    for (const auto &section : sections) {
        if (section.second.size() >
            std::numeric_limits<std::uint32_t>::max())
            return fail(error, "bytecode cache section is too large");
        section_entry entry;
        entry.id = section.first;
        entry.offset = (std::uint32_t)offset;
        entry.size = (std::uint32_t)section.second.size();
        table.push_back(entry);
        offset += section.second.size();
    }

    transfer_codec::writer out;
    out.raw(std::string(kMagic, sizeof(kMagic)));
    out.u16(kFormatVersion);
    out.u16((std::uint16_t)header_size);
    out.u32(header.flags);
    out.u32(header.runtime_abi_hash);
    out.u32(header.bytecode_ir_codec_version);
    out.u32(header.typecheck_mode);
    out.u64(header.build_id);
    out.u32(header.dep_closure_hash);
    out.u32(header.std_hash);
    out.u32(header.compiler_hash);
    out.str(header.platform_key);
    out.u32((std::uint32_t)table.size());
    for (const section_entry &entry : table) {
        out.u32((std::uint32_t)entry.id);
        out.u32(entry.offset);
        out.u32(entry.size);
    }
    if (out.data.size() != header_size)
        return fail(error, "bytecode cache header size mismatch");
    for (const auto &section : sections)
        out.raw(section.second);

    out.raw(ski_sha256_bytes(out.data));
    output = std::move(out.data);
    return true;
}

bool decode_artifact(
    const std::string &data, const artifact_header &expected,
    artifact_header &header,
    std::vector<std::pair<Section, std::string>> &sections,
    std::string &error) {
    sections.clear();
    error.clear();
    header = artifact_header{};
    constexpr std::size_t kTrailer = 32;
    if (data.size() < sizeof(kMagic) + kTrailer)
        return fail(error, "truncated bytecode cache artifact");
    if (std::memcmp(data.data(), kMagic, sizeof(kMagic)) != 0)
        return fail(error, "invalid bytecode cache magic");

    const std::string_view body(data.data(), data.size() - kTrailer);
    const std::string_view trailer(data.data() + data.size() - kTrailer,
                                   kTrailer);
    if (ski_sha256_bytes(body) != trailer)
        return fail(error, "bytecode cache checksum mismatch");

    transfer_codec::reader in(body);
    in.pos = sizeof(kMagic);
    std::uint16_t format = 0;
    std::uint16_t header_size = 0;
    if (!in.u16(format) || !in.u16(header_size) || !in.u32(header.flags) ||
        !in.u32(header.runtime_abi_hash) ||
        !in.u32(header.bytecode_ir_codec_version) ||
        !in.u32(header.typecheck_mode) || !in.u64(header.build_id) ||
        !in.u32(header.dep_closure_hash) || !in.u32(header.std_hash) ||
        !in.u32(header.compiler_hash) || !in.str(header.platform_key))
        return fail(error, "truncated bytecode cache header");
    if (format != kFormatVersion)
        return fail(error, "unsupported bytecode cache format");
    header.format_version = format;
    if ((header.flags & ~kKnownFlags) != 0)
        return fail(error, "unknown bytecode cache flags");
    if (header_size < in.pos || header_size > body.size())
        return fail(error, "invalid bytecode cache header size");

    std::uint32_t section_count = 0;
    if (!in.u32(section_count) || section_count > kMaxSections)
        return fail(error, "invalid bytecode cache section count");
    std::vector<section_entry> table;
    table.reserve(section_count);
    std::unordered_set<std::uint32_t> seen;
    for (std::uint32_t i = 0; i < section_count; ++i) {
        std::uint32_t id = 0;
        section_entry entry;
        if (!in.u32(id) || !in.u32(entry.offset) || !in.u32(entry.size))
            return fail(error, "truncated bytecode cache section table");
        if (!known_section(id))
            return fail(error, "unknown bytecode cache section");
        if (!seen.insert(id).second)
            return fail(error, "duplicate bytecode cache section");
        entry.id = (Section)id;
        if (entry.offset < header_size ||
            entry.offset > body.size() ||
            entry.size > body.size() - entry.offset)
            return fail(error, "bytecode cache section out of bounds");
        table.push_back(entry);
    }
    if (in.pos != header_size)
        return fail(error, "bytecode cache header size mismatch");
    for (std::size_t i = 0; i < table.size(); ++i) {
        for (std::size_t j = i + 1; j < table.size(); ++j) {
            const section_entry &a = table[i];
            const section_entry &b = table[j];
            const std::uint64_t a_end =
                (std::uint64_t)a.offset + a.size;
            const std::uint64_t b_end =
                (std::uint64_t)b.offset + b.size;
            if (a.offset < b_end && b.offset < a_end)
                return fail(error, "overlapping bytecode cache sections");
        }
    }

    if (!fingerprint_matches(header, expected))
        return fail(error, "bytecode cache fingerprint mismatch");

    header.sections = table;
    for (const section_entry &entry : table)
        sections.emplace_back(entry.id,
                              std::string(body.substr(entry.offset,
                                                      entry.size)));
    return true;
}

bool read_artifact(const std::string &path, const artifact_header &expected,
                   artifact_header &header,
                   std::vector<std::pair<Section, std::string>> &sections,
                   std::string &error) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        error = "bytecode cache miss";
        return false;
    }
    in.seekg(0, std::ios::end);
    const std::streamoff size = in.tellg();
    constexpr std::streamoff kMaxArtifact = 512ll * 1024 * 1024;
    if (size < 0 || size > kMaxArtifact) {
        error = "bytecode cache artifact is too large";
        return false;
    }
    in.seekg(0);
    std::string data((std::size_t)size, '\0');
    if (size > 0 && !in.read(data.data(), size)) {
        error = "failed to read bytecode cache artifact";
        return false;
    }
    return decode_artifact(data, expected, header, sections, error);
}

bool write_artifact(const std::string &path, const std::string &data,
                    std::string &error) {
    const std::filesystem::path target(path);
    std::error_code ec;
    if (target.has_parent_path())
        std::filesystem::create_directories(target.parent_path(), ec);
    if (ec) {
        error = "cannot create bytecode cache directory: " + ec.message();
        return false;
    }
    /* Concurrent writers must never share a temporary file. */
    static std::atomic<std::uint64_t> counter{0};
    std::random_device random;
    const std::string suffix =
        ".tmp." +
        std::to_string(std::chrono::steady_clock::now()
                           .time_since_epoch()
                           .count()) +
        "." + std::to_string(counter.fetch_add(1)) + "." +
        std::to_string(random());
    const std::filesystem::path temporary = target.string() + suffix;
    {
        std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
        if (!out) {
            error = "cannot open bytecode cache artifact for writing";
            return false;
        }
        out.write(data.data(), (std::streamsize)data.size());
        out.flush();
        if (!out) {
            error = "failed to write bytecode cache artifact";
            out.close();
            std::filesystem::remove(temporary, ec);
            return false;
        }
    }
    std::filesystem::rename(temporary, target, ec);
    if (ec) {
        /* Windows does not replace an existing target on rename. */
        std::error_code ignored;
        std::filesystem::remove(target, ignored);
        ec.clear();
        std::filesystem::rename(temporary, target, ec);
    }
    if (ec) {
        std::error_code ignored;
        std::filesystem::remove(temporary, ignored);
        error = "cannot publish bytecode cache artifact: " + ec.message();
        return false;
    }
    return true;
}

bool dependency_hash(const std::string &directory, std::uint32_t &hash,
                     std::string &error) {
    std::string source_hash;
    if (!ski::modfile::dirhash(directory, source_hash, error))
        return false;
    hash = digest_u32(source_hash);
    return true;
}

bool module_header(const std::string &directory,
                   std::uint32_t typecheck_mode, artifact_header &header,
                   std::string &error) {
    header = artifact_header{};
    apply_runtime_profile(header);
    header.typecheck_mode = typecheck_mode;
    return dependency_hash(directory, header.dep_closure_hash, error);
}

bool load_module_artifact(
    const std::string &module_path, const std::string &version,
    const std::string &directory, std::uint32_t typecheck_mode,
    artifact_header &header,
    std::vector<std::pair<Section, std::string>> &sections,
    std::string &error) {
    artifact_header expected;
    if (!module_header(directory, typecheck_mode, expected, error))
        return false;
    const std::string path =
        artifact_path(module_path, version, artifact_key(expected));
    return read_artifact(path, expected, header, sections, error);
}

namespace {

SKI_THREAD_LOCAL std::vector<cache_slot> g_cache_slots;
SKI_THREAD_LOCAL artifact_sink g_artifact_sink;
SKI_THREAD_LOCAL bool g_artifact_sink_active = false;

} // namespace

void push_cache_slot(cache_slot slot) {
    g_cache_slots.push_back(std::move(slot));
}

void pop_cache_slot() {
    if (!g_cache_slots.empty())
        g_cache_slots.pop_back();
}

cache_slot *active_cache_slot() {
    return g_cache_slots.empty() ? nullptr : &g_cache_slots.back();
}

void set_artifact_sink(artifact_sink sink) {
    g_artifact_sink = std::move(sink);
    g_artifact_sink_active = static_cast<bool>(g_artifact_sink);
}

artifact_sink *active_artifact_sink() {
    return g_artifact_sink_active ? &g_artifact_sink : nullptr;
}

} // namespace store
} // namespace bc
} // namespace ski
