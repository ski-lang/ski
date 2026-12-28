#include "image_store.h"

#include "path.h"
#include "sha256.h"
#include "thread_transfer_codec.h"

#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <unordered_map>

#ifdef SKI_ENABLE_ZLIB
#include <zlib.h>
#endif

namespace ski {
namespace bc {
namespace store {

namespace {

constexpr char kImageMagic[] = {'S', 'K', 'I', 'I', 'M', 'G'};
constexpr std::uint32_t kMaxModules = 1000000u;

bool fail(std::string &error, const char *message) {
    error = message;
    return false;
}

bool fail(std::string &error, const std::string &message) {
    error = message;
    return false;
}

void write_image_header(transfer_codec::writer &out,
                        const application_image &image,
                        std::uint32_t header_size, std::uint32_t flags) {
    out.raw(std::string(kImageMagic, sizeof(kImageMagic)));
    out.u16(kImageFormatVersion);
    out.u32(header_size);
    out.u32(flags);
    out.u32(image.fingerprint.runtime_abi_hash);
    out.u32(image.fingerprint.bytecode_ir_codec_version);
    out.u32(image.fingerprint.typecheck_mode);
    out.u64(image.fingerprint.build_id);
    out.u32(image.fingerprint.std_hash);
    out.u32(image.fingerprint.compiler_hash);
    out.str(image.fingerprint.platform_key);
    out.str(image.entry.source_name);
    out.str(image.entry.source);
    out.u32(image.entry.line_count);
    out.u32((std::uint32_t)image.entry.irs.size());
    for (std::string_view ir : image.entry.irs)
        out.str(ir);
    out.u32((std::uint32_t)image.entry.native_code_ids.size());
    for (const auto &id : image.entry.native_code_ids)
        out.raw(std::string(reinterpret_cast<const char *>(id.data()),
                            id.size()));
    out.str(image.native_provider);
    out.u32((std::uint32_t)image.modules.size());
    for (const image_module &module : image.modules) {
        out.str(module.path);
        out.str(module.version);
        out.str(module.key);
        out.str(module.source_name);
        const bool has_artifact = !module.payload.empty();
        out.u8(has_artifact ? 1 : 2);
        out.u32((std::uint32_t)(has_artifact ? module.payload.size()
                                            : module.source.size()));
        out.u8(module.has_native_code_id ? 1 : 0);
        if (module.has_native_code_id)
            out.raw(std::string(
                reinterpret_cast<const char *>(module.native_code_id.data()),
                module.native_code_id.size()));
    }
    bytecode_requirements requirements;
    requirements.min_reader_version =
        image.min_reader_version != 0
            ? image.min_reader_version
            : image.fingerprint.bytecode_ir_codec_version;
    requirements.has_min_reader_version = true;
    requirements.feature_flags = image.feature_flags;
    requirements.has_feature_flags = image.feature_flags != 0;
    out.raw(make_compat_extension_block(requirements));
}

} // namespace

bool encode_image(const application_image &image,
                  const image_encode_options &options, std::string &output,
                  std::string &error) {
    output.clear();
    error.clear();
    if (image.modules.size() > kMaxModules)
        return fail(error, "too many modules in application image");
    if (!image.entry.native_code_ids.empty() &&
        image.entry.native_code_ids.size() != image.entry.irs.size())
        return fail(error, "application image entry code ids do not match "
                           "entry irs");
#ifdef SKI_ENABLE_ZLIB
#else
    if (options.compress)
        return fail(error,
                    "application image compression is not available in "
                    "this build");
#endif
    std::uint32_t flags = image.hermetic ? kImageFlagHermetic : 0u;
    if (options.compress)
        flags |= kImageFlagCompressed;
    /* Serialize the header once with a placeholder size, then patch the u32
     * header-size field (magic 6 bytes + u16 format precede it). */
    transfer_codec::writer out;
    write_image_header(out, image, 0, flags);
    if (out.data.size() > std::numeric_limits<std::uint32_t>::max())
        return fail(error, "application image header is too large");
    const std::uint32_t header_size = (std::uint32_t)out.data.size();
    for (int i = 0; i < 4; ++i)
        out.data[8 + i] = (char)((header_size >> (8 * i)) & 0xFF);
    std::size_t payload_total = 0;
    for (const image_module &module : image.modules) {
        if (module.payload.size() >
            std::numeric_limits<std::uint32_t>::max())
            return fail(error, "application image module is too large");
        payload_total +=
            module.payload.empty() ? module.source.size()
                                   : module.payload.size();
    }
    std::string payload;
    payload.reserve(payload_total);
    for (const image_module &module : image.modules) {
        if (module.payload.empty())
            payload += module.source;
        else
            payload += module.payload;
    }
    if (options.compress) {
#ifdef SKI_ENABLE_ZLIB
        uLongf bound = compressBound((uLong)payload.size());
        std::string compressed(bound, '\0');
        const int status =
            compress2((Bytef *)compressed.data(), &bound,
                      (const Bytef *)payload.data(), (uLong)payload.size(),
                      Z_DEFAULT_COMPRESSION);
        if (status != Z_OK)
            return fail(error, "application image compression failed");
        compressed.resize(bound);
        payload = std::move(compressed);
#endif
    }
    out.raw(payload);
    out.raw(ski_sha256_bytes(out.data));
    output = std::move(out.data);
    return true;
}

bool encode_image(const application_image &image, std::string &output,
                  std::string &error) {
    return encode_image(image, image_encode_options{}, output, error);
}

bool decode_image(std::string_view data,
                  const artifact_header &expected,
                  application_image &image, std::string &error,
                  const image_decode_options &options) {
    image = application_image{};
    error.clear();
    constexpr std::size_t kTrailer = 32;
    if (data.size() < sizeof(kImageMagic) + kTrailer)
        return fail(error, "truncated application image");
    if (std::memcmp(data.data(), kImageMagic, sizeof(kImageMagic)) != 0)
        return fail(error, "invalid application image magic");
    const std::string_view body(data.data(), data.size() - kTrailer);
    const std::string_view trailer(data.data() + data.size() - kTrailer,
                                   kTrailer);
    if (ski_sha256_bytes(body) != trailer)
        return fail(error, "application image checksum mismatch");

    std::uint16_t format = 0;
    std::uint32_t header_size = 0;
    std::uint32_t flags = 0;
    std::vector<std::uint32_t> sizes;
    std::vector<std::uint8_t> kinds;
    std::uint64_t total = 0;
    {
        /* First pass over the input: validate the header and record sizes.
         * Strings are viewed, not copied, so nothing is allocated per item. */
        transfer_codec::reader in(body);
        in.pos = sizeof(kImageMagic);
        artifact_header fingerprint;
        std::string_view platform_key;
        std::string_view source_name;
        std::string_view source_view;
        std::string_view ignored;
        if (!in.u16(format) || !in.u32(header_size) || !in.u32(flags) ||
            !in.u32(fingerprint.runtime_abi_hash) ||
            !in.u32(fingerprint.bytecode_ir_codec_version) ||
            !in.u32(fingerprint.typecheck_mode) ||
            !in.u64(fingerprint.build_id) ||
            !in.u32(fingerprint.std_hash) ||
            !in.u32(fingerprint.compiler_hash) ||
            !in.str_view(platform_key) || !in.str_view(source_name) ||
            !in.str_view(source_view) || !in.u32(image.entry.line_count))
            return fail(error, "truncated application image header");
        fingerprint.platform_key.assign(platform_key);
        image.entry.source_name.assign(source_name);
        image.entry.source_size = (std::uint32_t)source_view.size();
        std::uint32_t entry_ir_count = 0;
        if (!in.u32(entry_ir_count) || entry_ir_count > kMaxModules)
            return fail(error, "invalid application image entry table");
        image.entry.ir_count = entry_ir_count;
        for (std::uint32_t i = 0; i < entry_ir_count; ++i) {
            if (!in.str_view(ignored))
                return fail(error,
                            "truncated application image entry table");
        }
        std::uint32_t entry_code_count = 0;
        if (!in.u32(entry_code_count) || entry_code_count > kMaxModules ||
            (entry_code_count != 0 &&
             entry_code_count != entry_ir_count))
            return fail(error,
                        "invalid application image entry code id table");
        for (std::uint32_t i = 0; i < entry_code_count; ++i) {
            if (!in.need(16))
                return fail(error,
                            "truncated application image entry code id table");
            in.pos += 16;
        }
        if (!in.str_view(ignored))
            return fail(error, "truncated application image provider");
        const compat_result format_compat = check_supported_version(
            format, kMinSupportedImageFormatVersion, kImageFormatVersion);
        if (format_compat == compat_result::TooNew)
            return fail(error,
                        "application image requires a newer runtime (format "
                        "version " +
                            std::to_string((unsigned)format) + ")");
        if (format_compat != compat_result::Ok)
            return fail(error, "unsupported application image format");
        if ((flags & ~(kImageFlagCompressed | kImageFlagHermetic)) != 0)
            return fail(error, "application image flags require a newer "
                               "runtime");
        image.hermetic = (flags & kImageFlagHermetic) != 0;
        std::uint32_t module_count = 0;
        if (!in.u32(module_count) || module_count > kMaxModules)
            return fail(error, "invalid application image module count");
        sizes.reserve(module_count);
        kinds.reserve(module_count);
        image.modules.reserve(module_count);
        for (std::uint32_t i = 0; i < module_count; ++i) {
            image_module module;
            std::uint32_t size = 0;
            std::uint8_t kind = 0;
            if (!in.str(module.path) || !in.str(module.version) ||
                !in.str(module.key) || !in.str(module.source_name) ||
                !in.u8(kind) || !in.u32(size))
                return fail(error,
                            "truncated application image module table");
            if (kind != 1 && kind != 2)
                return fail(error, "invalid application image module kind");
            std::uint8_t has_code_id = 0;
            if (!in.u8(has_code_id) || has_code_id > 1)
                return fail(error, "invalid application image module code id");
            if (has_code_id) {
                if (!in.need(16))
                    return fail(error,
                                "truncated application image module code id");
                std::memcpy(module.native_code_id.data(),
                            in.data.data() + in.pos, 16);
                in.pos += 16;
                module.has_native_code_id = true;
            }
            module.stored_kind = kind;
            module.stored_size = size;
            total += size;
            sizes.push_back(size);
            kinds.push_back(kind);
            image.modules.push_back(std::move(module));
        }
        if (in.pos > header_size)
            return fail(error, "application image header size mismatch");
        bytecode_requirements requirements;
        compat_result extension_result = compat_result::Ok;
        std::string extension_error;
        if (!parse_compat_extension_block(in.data, in.pos, header_size,
                                          requirements, extension_result,
                                          extension_error)) {
            if (extension_result == compat_result::TooNew)
                return fail(error, "application image requires a newer "
                                   "runtime (" +
                                      extension_error + ")");
            return fail(error, "invalid application image header extension: " +
                                   extension_error);
        }
        in.pos = header_size;
        if (requirements.has_min_reader_version)
            image.min_reader_version = requirements.min_reader_version;
        if (requirements.has_feature_flags)
            image.feature_flags = requirements.feature_flags;

        fingerprint.format_version = std::uint32_t(kFormatVersion);
        image.fingerprint = fingerprint;
        const compat_result abi_compat =
            proto_abi_version_compat(fingerprint.bytecode_ir_codec_version);
        if (abi_compat == compat_result::TooNew)
            return fail(error,
                        "application image requires a newer runtime "
                        "(BytecodeIr ABI " +
                            std::to_string(
                                (unsigned)fingerprint.bytecode_ir_codec_version) +
                            ")");
        if (abi_compat == compat_result::TooOld)
            return fail(error,
                        "application image BytecodeIr ABI is no longer "
                        "supported");
        const compat_result requirements_compat = check_compat_requirements(
            requirements, fingerprint.bytecode_ir_codec_version,
            kMinSupportedProtoAbiVersion, kProtoAbiVersion);
        if (requirements_compat == compat_result::TooNew)
            return fail(error,
                        "application image requires a newer runtime "
                        "(BytecodeIr ABI " +
                            std::to_string(
                                (unsigned)image_effective_min_reader_version(
                                    image)) +
                            " or feature flags)");
        if (requirements_compat == compat_result::TooOld)
            return fail(error,
                        "application image BytecodeIr ABI is no longer "
                        "supported");
        if (!image_fingerprint_matches(image.fingerprint, expected))
            return fail(error, "application image fingerprint mismatch");
        /* Same bound as read_image_file: the decoded payload may not exceed
         * the maximum accepted image file size. */
        constexpr std::uint64_t kMaxPayload = 2ull * 1024 * 1024 * 1024;
        if (total > kMaxPayload)
            return fail(error, "application image payload is too large");
    }

    image.compressed = (flags & kImageFlagCompressed) != 0;
    if (!options.load_payloads) {
        /* Metadata-only load: the module table and entry sizes are decoded,
         * but the payload buffer is never built or decompressed. */
        return true;
    }

    /* One stable buffer holds the header (entry source and statement Protos)
     * and the module payloads; everything below is a slice of it. */
    image.payload_storage = std::make_unique<std::string>();
    std::string &storage = *image.payload_storage;
    if (flags & kImageFlagCompressed) {
#ifdef SKI_ENABLE_ZLIB
        storage.resize(header_size + (std::size_t)total);
        std::memcpy(storage.data(), body.data(), header_size);
        uLongf destination = (uLongf)total;
        const int status = uncompress(
            (Bytef *)storage.data() + header_size, &destination,
            (const Bytef *)(body.data() + header_size),
            (uLong)(body.size() - header_size));
        if (status != Z_OK || destination != total)
            return fail(error, "application image decompression failed");
#else
        return fail(error,
                    "compressed application image is not supported by "
                    "this build");
#endif
    } else {
        if ((std::uint64_t)header_size + total != body.size())
            return fail(error, "application image payload size mismatch");
        storage.assign(body.data(), body.size());
    }

    {
        /* Second pass over the shared buffer: record the entry source and
         * statement Protos as slices. */
        transfer_codec::reader in(storage);
        in.pos = sizeof(kImageMagic);
        std::uint16_t ignored16 = 0;
        std::uint32_t ignored32 = 0;
        std::uint64_t ignored64 = 0;
        std::string_view ignored;
        if (!in.u16(ignored16) || !in.u32(ignored32) ||
            !in.u32(ignored32) || !in.u32(ignored32) ||
            !in.u32(ignored32) || !in.u32(ignored32) ||
            !in.u64(ignored64) ||
            !in.u32(ignored32) || !in.u32(ignored32) ||
            !in.str_view(ignored) || !in.str_view(ignored) ||
            !in.str_view(image.entry.source) || !in.u32(ignored32))
            return fail(error, "truncated application image header");
        std::uint32_t entry_ir_count = 0;
        if (!in.u32(entry_ir_count) || entry_ir_count > kMaxModules)
            return fail(error, "invalid application image entry table");
        image.entry.irs.reserve(entry_ir_count);
        for (std::uint32_t i = 0; i < entry_ir_count; ++i) {
            std::string_view ir;
            if (!in.str_view(ir))
                return fail(error,
                            "truncated application image entry table");
            image.entry.irs.push_back(ir);
        }
        std::uint32_t entry_code_count = 0;
        if (!in.u32(entry_code_count) || entry_code_count > kMaxModules ||
            (entry_code_count != 0 &&
             entry_code_count != entry_ir_count))
            return fail(error,
                        "invalid application image entry code id table");
        image.entry.native_code_ids.resize(entry_code_count);
        for (std::uint32_t i = 0; i < entry_code_count; ++i) {
            if (!in.need(16))
                return fail(error,
                            "truncated application image entry code id table");
            std::memcpy(image.entry.native_code_ids[i].data(),
                        in.data.data() + in.pos, 16);
            in.pos += 16;
        }
        std::string_view provider;
        if (!in.str_view(provider))
            return fail(error, "truncated application image provider");
        image.native_provider.assign(provider);
    }

    std::size_t offset = header_size;
    for (std::size_t i = 0; i < image.modules.size(); ++i) {
        const std::string_view slice(storage.data() + offset, sizes[i]);
        if (kinds[i] == 1)
            image.modules[i].payload = slice;
        else
            image.modules[i].source = std::string(slice);
        offset += sizes[i];
    }
    return true;
}

bool image_has_native_provider(std::string_view data) {
    constexpr std::size_t kTrailer = 32;
    if (data.size() < sizeof(kImageMagic) + kTrailer ||
        std::memcmp(data.data(), kImageMagic, sizeof(kImageMagic)) != 0)
        return false;
    std::string_view body(data.data(), data.size() - kTrailer);
    transfer_codec::reader in(body);
    in.pos = sizeof(kImageMagic);
    std::uint16_t format = 0;
    std::uint32_t header_size = 0;
    std::uint32_t flags = 0;
    std::uint32_t ignored32 = 0;
    std::uint64_t ignored64 = 0;
    std::string_view ignored;
    if (!in.u16(format) ||
        check_supported_version(format, kMinSupportedImageFormatVersion,
                                kImageFormatVersion) != compat_result::Ok ||
        !in.u32(header_size) || !in.u32(flags) ||
        (flags & ~(kImageFlagCompressed | kImageFlagHermetic)) != 0 ||
        !in.u32(ignored32) || !in.u32(ignored32) ||
        !in.u32(ignored32) || !in.u64(ignored64) ||
        !in.u32(ignored32) || !in.u32(ignored32) ||
        !in.str_view(ignored) || !in.str_view(ignored) ||
        !in.str_view(ignored) || !in.u32(ignored32))
        return false;
    std::uint32_t ir_count = 0;
    if (!in.u32(ir_count) || ir_count > kMaxModules)
        return false;
    for (std::uint32_t i = 0; i < ir_count; ++i) {
        if (!in.str_view(ignored))
            return false;
    }
    std::uint32_t entry_code_count = 0;
    if (!in.u32(entry_code_count) || entry_code_count > kMaxModules ||
        (entry_code_count != 0 && entry_code_count != ir_count))
        return false;
    const std::size_t code_id_bytes =
        static_cast<std::size_t>(entry_code_count) * 16u;
    if (!in.need(code_id_bytes))
        return false;
    in.pos += code_id_bytes;
    std::string_view provider;
    return in.str_view(provider) && !provider.empty();
}

bool read_image_file(const std::string &path,
                     const artifact_header &expected,
                     application_image &image, std::string &error,
                     const image_decode_options &options) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        error = "cannot read application image: " + path;
        return false;
    }
    in.seekg(0, std::ios::end);
    const std::streamoff size = in.tellg();
    constexpr std::streamoff kMaxImage = 2ll * 1024 * 1024 * 1024;
    if (size < 0 || size > kMaxImage) {
        error = "application image is too large";
        return false;
    }
    in.seekg(0);
    std::string data((std::size_t)size, '\0');
    if (size > 0 && !in.read(data.data(), size)) {
        error = "failed to read application image";
        return false;
    }
    return decode_image(data, expected, image, error, options);
}

bool write_image_file(const std::string &path, const std::string &data,
                      std::string &error) {
    return write_artifact(path, data, error);
}

namespace {

SKI_THREAD_LOCAL const application_image *g_active_image = nullptr;
SKI_THREAD_LOCAL std::string g_active_image_path;
SKI_THREAD_LOCAL std::unordered_map<std::string, std::size_t> g_module_index;
/* Virtual source root for manifest-bearing modules.  Nothing is written to
 * disk: the paths only exist so package resolution keeps its path-based
 * shape, and image_manifest_source() serves the manifest text from memory. */
SKI_THREAD_LOCAL std::filesystem::path g_source_root;
SKI_THREAD_LOCAL std::unordered_map<std::string, std::string> g_source_paths;
SKI_THREAD_LOCAL std::unordered_map<std::string, std::string> g_source_dirs;

std::string normalized_key(const std::filesystem::path &path) {
    return path_to_utf8(path.lexically_normal());
}

void release_source_root() {
    g_source_paths.clear();
    g_source_dirs.clear();
    g_source_root.clear();
}

} // namespace

void install_active_image(const application_image &image) {
    uninstall_active_image();
    g_active_image = &image;
    g_module_index.reserve(image.modules.size());
    for (std::size_t i = 0; i < image.modules.size(); ++i)
        g_module_index.emplace(image.modules[i].path, i);
    bool has_source = false;
    for (const image_module &module : image.modules) {
        if (!module.source.empty()) {
            has_source = true;
            break;
        }
    }
    if (!has_source)
        return;
    static std::atomic<std::uint64_t> counter{0};
    g_source_root =
        std::filesystem::temp_directory_path() /
        ("ski-image-src-" +
         std::to_string(std::chrono::steady_clock::now()
                            .time_since_epoch()
                            .count()) +
         "-" + std::to_string(counter.fetch_add(1)));
    for (const image_module &module : image.modules) {
        if (module.source.empty())
            continue;
        std::filesystem::path relative;
        std::size_t start = 0;
        for (;;) {
            const std::size_t dot = module.path.find('.', start);
            relative /=
                module.path.substr(start, dot == std::string::npos
                                              ? std::string::npos
                                              : dot - start);
            if (dot == std::string::npos)
                break;
            start = dot + 1;
        }
        relative /= "module.ski";
        const std::filesystem::path full = g_source_root / relative;
        g_source_paths[module.path] = path_to_utf8(full);
        g_source_dirs[normalized_key(full.parent_path())] = module.path;
    }
}

void uninstall_active_image() {
    g_active_image = nullptr;
    g_active_image_path.clear();
    g_module_index.clear();
    release_source_root();
}

void set_active_image_path(const std::string &path) {
    g_active_image_path = path;
}

const std::string &active_image_path() { return g_active_image_path; }

bool image_active() {
    return g_active_image != nullptr;
}

bool image_hermetic() {
    return g_active_image && g_active_image->hermetic;
}

const application_image *active_image() {
    return g_active_image;
}

const image_module *find_image_module(const std::string &dotted) {
    if (!g_active_image)
        return nullptr;
    const auto found = g_module_index.find(dotted);
    if (found == g_module_index.end())
        return nullptr;
    return &g_active_image->modules[found->second];
}

const std::string *image_source_path(const std::string &dotted) {
    auto found = g_source_paths.find(dotted);
    return found == g_source_paths.end() ? nullptr : &found->second;
}

const std::string *image_manifest_source(const std::string &directory) {
    if (!g_active_image || g_source_dirs.empty())
        return nullptr;
    const auto found = g_source_dirs.find(
        normalized_key(std::filesystem::path(path_from_utf8(directory))));
    if (found == g_source_dirs.end())
        return nullptr;
    const image_module *module = find_image_module(found->second);
    if (!module || module->source.empty())
        return nullptr;
    return &module->source;
}

namespace {

std::filesystem::path lexical_absolute_path(const std::string &text) {
    std::filesystem::path path = path_from_utf8(text).lexically_normal();
    if (path.is_relative()) {
        std::error_code ec;
        const std::filesystem::path cwd = std::filesystem::current_path(ec);
        if (!ec)
            path = (cwd / path).lexically_normal();
    }
    return path;
}

bool relative_stays_within(const std::filesystem::path &relative) {
    if (relative.empty())
        return false;
    auto first = relative.begin();
    return first == relative.end() || *first != "..";
}

std::string dotted_from_relative(const std::filesystem::path &relative) {
    std::string dotted;
    for (const std::filesystem::path &part : relative) {
        if (part == ".")
            continue;
        if (!dotted.empty())
            dotted += '.';
        dotted += part.string();
    }
    return dotted;
}

} // namespace

const image_module *find_image_module_by_source_file(
    const std::string &file) {
    if (g_source_root.empty() || !g_active_image)
        return nullptr;
    const std::filesystem::path file_path =
        lexical_absolute_path(file);
    const std::filesystem::path relative =
        file_path.lexically_relative(g_source_root.lexically_normal());
    if (!relative.empty() && relative_stays_within(relative)) {
        std::filesystem::path module_relative = relative;
        module_relative.replace_extension();
        const std::string dotted = dotted_from_relative(module_relative);
        if (!dotted.empty()) {
            if (const image_module *module = find_image_module(dotted))
                return module;
        }
    }
    for (const image_module &module : g_active_image->modules) {
        if (module.source_name.empty() || module.source_name[0] == '<')
            continue;
        if (lexical_absolute_path(module.source_name) == file_path)
            return &module;
    }
    return nullptr;
}

std::string image_module_prefix(const std::string &directory) {
    if (!g_active_image)
        return std::string();
    auto strip_last = [](const std::string &dotted) {
        const std::size_t dot = dotted.rfind('.');
        return dot == std::string::npos ? std::string()
                                        : dotted.substr(0, dot);
    };
    const std::filesystem::path dir_path = lexical_absolute_path(directory);
    if (!g_source_root.empty()) {
        const std::filesystem::path relative = dir_path.lexically_relative(
            g_source_root.lexically_normal());
        if (relative_stays_within(relative)) {
            const std::string prefix = dotted_from_relative(relative);
            if (!prefix.empty())
                return prefix;
        }
    }
    /* Import descriptors captured the build-time source directory.  Map it
     * onto the virtual module prefix using lexical path comparison only; the
     * image may be hermetic and must not pay filesystem canonicalization for
     * every relative import. */
    for (const image_module &module : g_active_image->modules) {
        if (module.source_name.empty() || module.source_name[0] == '<')
            continue;
        const std::filesystem::path source =
            lexical_absolute_path(module.source_name);
        const std::filesystem::path parent = source.parent_path();
        if (parent.empty())
            continue;
        const std::filesystem::path relative =
            dir_path.lexically_relative(parent);
        if (!relative_stays_within(relative))
            continue;
        const std::string base =
            source.filename() == "module.ski" ? module.path
                                              : strip_last(module.path);
        if (base.empty())
            continue;
        const std::string suffix = dotted_from_relative(relative);
        return suffix.empty() ? base : base + "." + suffix;
    }
    return std::string();
}

std::string image_module_directory(const std::string &dotted) {
    if (!g_active_image || g_source_root.empty())
        return std::string();
    if (const std::string *path = image_source_path(dotted))
        return path_to_utf8(path_from_utf8(*path).parent_path());
    std::vector<std::string> parts;
    std::size_t start = 0;
    while (start <= dotted.size()) {
        const std::size_t dot = dotted.find('.', start);
        parts.push_back(dotted.substr(
            start, dot == std::string::npos ? std::string::npos
                                            : dot - start));
        if (dot == std::string::npos)
            break;
        start = dot + 1;
    }
    std::filesystem::path directory = g_source_root;
    for (std::size_t i = 0; i + 1 < parts.size(); ++i)
        directory /= parts[i];
    return path_to_utf8(directory);
}

std::string image_enclosing_module(const std::string &dotted) {
    std::string prefix = dotted;
    for (;;) {
        if (const image_module *module = find_image_module(prefix)) {
            if (!module->source.empty())
                return prefix;
        }
        const std::size_t dot = prefix.rfind('.');
        if (dot == std::string::npos)
            return dotted;
        prefix.resize(dot);
    }
}

} // namespace store
} // namespace bc
} // namespace ski
