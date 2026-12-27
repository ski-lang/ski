#include "embed_image.h"

#include "platform.h"
#include "bytecode_ir_store.h"
#include "sha256.h"
#include "thread_transfer_codec.h"
#ifndef SKI_NATIVE_AOT_RUNTIME
#include "vm_internal.h"
#endif

#include <cstring>
#include <limits>
#include <utility>

#ifdef SKI_ENABLE_ZLIB
#include <zlib.h>
#endif

namespace ski {
namespace bc {
namespace store {

namespace {

bool fail(embed_error &error, embed_error_kind kind, std::string message) {
    error.kind = kind;
    error.message = std::move(message);
    return false;
}

bool write_string(transfer_codec::writer &out, const std::string &value,
                  embed_error &error, const char *what) {
    if (value.size() > transfer_codec::kCodecMaxString)
        return fail(error, embed_error_kind::Limit,
                    std::string(what) + " is too large");
    out.str(value);
    return true;
}

void write_u32_at(std::string &data, std::size_t offset, std::uint32_t value) {
    for (int i = 0; i < 4; ++i)
        data[offset + (std::size_t)i] =
            (char)((value >> (8 * i)) & 0xFFu);
}

} // namespace

const char *embed_error_kind_name(embed_error_kind kind) {
    switch (kind) {
        case embed_error_kind::None: return "none";
        case embed_error_kind::Format: return "embed.format";
        case embed_error_kind::Truncated: return "embed.truncated";
        case embed_error_kind::Limit: return "embed.limit";
        case embed_error_kind::Checksum: return "embed.checksum";
        case embed_error_kind::Fingerprint: return "embed.fingerprint";
        case embed_error_kind::Payload: return "embed.payload";
        case embed_error_kind::NativeUnsupported:
            return "embed.native_unsupported";
        case embed_error_kind::Toolchain: return "embed.toolchain";
        case embed_error_kind::Runtime: return "embed.runtime";
        case embed_error_kind::Link: return "embed.link";
        case embed_error_kind::Deps: return "embed.deps";
        case embed_error_kind::Output: return "embed.output";
    }
    return "embed.format";
}

static std::uint8_t normalize_embed_profile(std::uint8_t profile) {
    // "full" is not a separate runtime profile; it shares app runtime identity.
    if (profile == (std::uint8_t)embed_profile::Full)
        return (std::uint8_t)embed_profile::App;
    return profile;
}

const char *embed_profile_name(std::uint8_t profile) {
    switch (normalize_embed_profile(profile)) {
        case (std::uint8_t)embed_profile::Embed: return "embed";
        case (std::uint8_t)embed_profile::App: return "app";
        default: return "invalid";
    }
}

bool parse_embed_profile(const std::string &name, std::uint8_t &profile) {
    if (name == "embed") {
        profile = (std::uint8_t)embed_profile::Embed;
        return true;
    }
    if (name == "app" || name == "full") {
        profile = (std::uint8_t)embed_profile::App;
        return true;
    }
    return false;
}

embed_runtime_profile current_embed_runtime_profile() {
    const runtime_profile runtime = current_runtime_profile();
    embed_runtime_profile profile;
    profile.bytecode_ir_codec_version = kProtoAbiVersion;
    profile.std_fingerprint = runtime.std_hash;
#ifdef SKI_PROFILE_ID
    profile.profile = static_cast<std::uint8_t>(SKI_PROFILE_ID);
#else
    profile.profile = static_cast<std::uint8_t>(embed_profile::Full);
#endif
    return profile;
}

void apply_embed_runtime_profile(embed_image &image) {
    const runtime_profile runtime = current_runtime_profile();
    image.runtime_abi_hash = runtime.runtime_abi_hash;
    image.bytecode_ir_codec_version = kProtoAbiVersion;
    image.std_fingerprint = runtime.std_hash;
#ifdef SKI_PROFILE_ID
    image.profile = static_cast<std::uint8_t>(SKI_PROFILE_ID);
#else
    image.profile = static_cast<std::uint8_t>(embed_profile::Full);
#endif
}

bool embed_image_fingerprint_matches(const embed_image &image,
                                     const embed_runtime_profile &expected) {
    if (check_supported_version(image.format_version,
                                kMinSupportedEmbedImageFormatVersion,
                                kEmbedImageFormatVersion) !=
        compat_result::Ok)
        return false;
    if (proto_abi_version_compat(image.bytecode_ir_codec_version) !=
        compat_result::Ok)
        return false;
    bytecode_requirements req;
    req.has_min_reader_version = image.min_reader_version != 0;
    req.min_reader_version = image.min_reader_version;
    req.has_feature_flags = image.feature_flags != 0;
    req.feature_flags = image.feature_flags;
    if (check_compat_requirements(req, image.bytecode_ir_codec_version,
                                  kMinSupportedProtoAbiVersion,
                                  kProtoAbiVersion) != compat_result::Ok)
        return false;
    return normalize_embed_profile(image.profile) ==
           normalize_embed_profile(expected.profile);
}

bool encode_embed_image(const embed_image &image, bool compress,
                        std::string &output, embed_error &error) {
    output.clear();
    error = embed_error{};
    if (image.format_version != kEmbedImageFormatVersion)
        return fail(error, embed_error_kind::Format,
                    "unsupported .skie image format version");
    if (image.profile > (std::uint8_t)embed_profile::Full)
        return fail(error, embed_error_kind::Format, "invalid .skie profile");
    if (image.entry_irs.size() > kEmbedMaxCount ||
        image.modules.size() > kEmbedMaxCount)
        return fail(error, embed_error_kind::Limit,
                    "embedded image table is too large");

    std::size_t payload_total = 0;
    for (const embed_image_module &module : image.modules) {
        if (module.payload.empty())
            return fail(error, embed_error_kind::Format,
                        "embedded image module payload is empty");
        if (module.payload.size() > std::numeric_limits<std::uint32_t>::max())
            return fail(error, embed_error_kind::Limit,
                        "embedded image module payload is too large");
        if (module.payload.size() > kEmbedMaxPayloadSize)
            return fail(error, embed_error_kind::Limit,
                        "embedded image module payload is too large");
        if (payload_total >
            kEmbedMaxPayloadSize - module.payload.size())
            return fail(error, embed_error_kind::Limit,
                        "embedded image payload is too large");
        payload_total += module.payload.size();
    }

    transfer_codec::writer out;
    out.raw(std::string(kEmbedImageMagic, sizeof(kEmbedImageMagic)));
    out.u16(image.format_version);
    out.u32(0); // header_size placeholder at offset 8
    const std::uint32_t flags = compress ? kEmbedFlagCompressed : 0u;
    out.u32(flags);
    out.u32(image.runtime_abi_hash);
    out.u32(image.bytecode_ir_codec_version);
    out.u32(image.std_fingerprint);
    out.u8(image.profile);
    out.u32(image.typecheck_mode);
    out.u64(image.build_id);
    if (!write_string(out, image.source_name, error, "embedded image source"))
        return false;
    if (!write_string(out, image.entry_name, error, "embedded image entry"))
        return false;
    out.u32(image.line_count);
    out.u32((std::uint32_t)image.entry_irs.size());
    for (const std::string &payload : image.entry_irs) {
        if (!write_string(out, payload, error, "embedded image entry payload"))
            return false;
    }
    out.u32((std::uint32_t)image.modules.size());
    for (const embed_image_module &module : image.modules) {
        if (!write_string(out, module.path, error, "embedded module path") ||
            !write_string(out, module.version, error,
                          "embedded module version") ||
            !write_string(out, module.key, error, "embedded module key") ||
            !write_string(out, module.source_name, error,
                          "embedded module source"))
            return false;
        out.u32((std::uint32_t)module.payload.size());
    }
    bytecode_requirements requirements;
    requirements.min_reader_version =
        image.min_reader_version != 0 ? image.min_reader_version
                                      : image.bytecode_ir_codec_version;
    requirements.has_min_reader_version = true;
    requirements.feature_flags = image.feature_flags;
    requirements.has_feature_flags = image.feature_flags != 0;
    out.raw(make_compat_extension_block(requirements));
    if (out.data.size() > kEmbedMaxHeaderSize)
        return fail(error, embed_error_kind::Limit,
                    "embedded image header is too large");
    write_u32_at(out.data, 8, (std::uint32_t)out.data.size());

    std::string payload;
    payload.reserve(payload_total);
    for (const embed_image_module &module : image.modules)
        payload.append(module.payload.data(), module.payload.size());
    if (compress) {
#ifdef SKI_ENABLE_ZLIB
        uLongf bound = compressBound((uLong)payload.size());
        std::string compressed(bound, '\0');
        const int status =
            compress2((Bytef *)compressed.data(), &bound,
                      (const Bytef *)payload.data(), (uLong)payload.size(),
                      Z_DEFAULT_COMPRESSION);
        if (status != Z_OK)
            return fail(error, embed_error_kind::Checksum,
                        "embedded image compression failed");
        compressed.resize((std::size_t)bound);
        payload = std::move(compressed);
#else
        return fail(error, embed_error_kind::Format,
                    "embedded image compression is not available in this build");
#endif
    }
    out.raw(payload);
    out.raw(ski_sha256_bytes(out.data));
    output = std::move(out.data);
    return true;
}

bool decode_embed_image(std::string_view data,
                        const embed_runtime_profile &expected,
                        embed_image &image, embed_error &error,
                        bool verify_protos) {
    image = embed_image{};
    error = embed_error{};
    constexpr std::size_t kTrailer = 32;
    if (data.size() < sizeof(kEmbedImageMagic) + 2 + 4 + 4 + kTrailer)
        return fail(error, embed_error_kind::Truncated,
                    "truncated embedded image");
    const std::string_view body(data.data(), data.size() - kTrailer);
    const std::string_view trailer(data.data() + body.size(), kTrailer);
    if (ski_sha256_bytes(body) != trailer)
        return fail(error, embed_error_kind::Checksum,
                    "embedded image checksum mismatch");

    transfer_codec::reader in(body);
    if (!in.need(sizeof(kEmbedImageMagic)) ||
        std::memcmp(in.data.data(), kEmbedImageMagic,
                    sizeof(kEmbedImageMagic)) != 0)
        return fail(error, embed_error_kind::Format,
                    "invalid embedded image magic");
    in.pos += sizeof(kEmbedImageMagic);

    std::uint16_t format_version = 0;
    std::uint32_t header_size = 0;
    std::uint32_t flags = 0;
    if (!in.u16(format_version) || !in.u32(header_size) || !in.u32(flags))
        return fail(error, embed_error_kind::Truncated,
                    "truncated embedded image header");
    const compat_result format_compat = check_supported_version(
        format_version, kMinSupportedEmbedImageFormatVersion,
        kEmbedImageFormatVersion);
    if (format_compat == compat_result::TooNew)
        return fail(error, embed_error_kind::Format,
                    "embedded image requires a newer runtime (format version " +
                        std::to_string((unsigned)format_version) + ")");
    if (format_compat != compat_result::Ok)
        return fail(error, embed_error_kind::Format,
                    "unsupported embedded image format version");
    if (flags & ~kEmbedFlagCompressed)
        return fail(error, embed_error_kind::Format,
                    "embedded image flags require a newer runtime");
    if (header_size > kEmbedMaxHeaderSize)
        return fail(error, embed_error_kind::Limit,
                    "embedded image header size is too large");
    if (header_size > body.size())
        return fail(error, embed_error_kind::Truncated,
                    "embedded image header is truncated");

    std::uint8_t profile = 0;
    if (!in.u32(image.runtime_abi_hash) ||
        !in.u32(image.bytecode_ir_codec_version) ||
        !in.u32(image.std_fingerprint) || !in.u8(profile) ||
        !in.u32(image.typecheck_mode) || !in.u64(image.build_id))
        return fail(error, embed_error_kind::Truncated,
                    "truncated embedded image header");
    if (profile > (std::uint8_t)embed_profile::Full)
        return fail(error, embed_error_kind::Format, "invalid embedded image profile");
    image.format_version = format_version;
    image.profile = profile;
    image.compressed = (flags & kEmbedFlagCompressed) != 0;

    auto read_string = [&](std::string &value, const char *what) -> bool {
        if (in.str(value))
            return true;
        if (in.error.find("too large") != std::string::npos)
            return fail(error, embed_error_kind::Limit,
                        std::string(what) + " is too large");
        return fail(error, embed_error_kind::Truncated,
                    std::string("truncated ") + what);
    };

    if (!read_string(image.source_name, "embedded image source") ||
        !read_string(image.entry_name, "embedded image entry"))
        return false;
    if (!in.u32(image.line_count))
        return fail(error, embed_error_kind::Truncated,
                    "truncated embedded image header");

    std::uint32_t entry_ir_count = 0;
    if (!in.u32(entry_ir_count))
        return fail(error, embed_error_kind::Truncated,
                    "truncated embedded image entry table");
    if (entry_ir_count > kEmbedMaxCount)
        return fail(error, embed_error_kind::Limit,
                    "embedded image entry table is too large");
    image.entry_irs.reserve(entry_ir_count);
    for (std::uint32_t i = 0; i < entry_ir_count; ++i) {
        std::string ir;
        if (!read_string(ir, "embedded image entry payload"))
            return false;
        image.entry_irs.push_back(std::move(ir));
    }

    std::uint32_t module_count = 0;
    if (!in.u32(module_count))
        return fail(error, embed_error_kind::Truncated,
                    "truncated embedded image module table");
    if (module_count > kEmbedMaxCount)
        return fail(error, embed_error_kind::Limit,
                    "embedded image module table is too large");
    image.modules.reserve(module_count);
    std::vector<std::uint32_t> module_sizes;
    module_sizes.reserve(module_count);
    std::size_t payload_total = 0;
    for (std::uint32_t i = 0; i < module_count; ++i) {
        embed_image_module module;
        std::uint32_t payload_size = 0;
        if (!read_string(module.path, "embedded module path") ||
            !read_string(module.version, "embedded module version") ||
            !read_string(module.key, "embedded module key") ||
            !read_string(module.source_name, "embedded module source"))
            return false;
        if (!in.u32(payload_size))
            return fail(error, embed_error_kind::Truncated,
                        "truncated embedded image module table");
        if (payload_size == 0)
            return fail(error, embed_error_kind::Format,
                        "embedded image module payload is empty");
        if (payload_size > kEmbedMaxPayloadSize)
            return fail(error, embed_error_kind::Limit,
                        "embedded image payload is too large");
        if (payload_total > kEmbedMaxPayloadSize - payload_size)
            return fail(error, embed_error_kind::Limit,
                        "embedded image payload is too large");
        payload_total += payload_size;
        module_sizes.push_back(payload_size);
        image.modules.push_back(std::move(module));
    }
    if (in.pos > header_size)
        return fail(error, embed_error_kind::Format,
                    "embedded image header size mismatch");
    bytecode_requirements requirements;
    compat_result extension_result = compat_result::Ok;
    std::string extension_error;
    if (!parse_compat_extension_block(in.data, in.pos, header_size,
                                      requirements, extension_result,
                                      extension_error)) {
        if (extension_result == compat_result::TooNew)
            return fail(error, embed_error_kind::Format,
                        "embedded image requires a newer runtime (" +
                            extension_error + ")");
        return fail(error, embed_error_kind::Format,
                    "invalid embedded image header extension: " +
                        extension_error);
    }
    in.pos = header_size;
    if (requirements.has_min_reader_version)
        image.min_reader_version = requirements.min_reader_version;
    if (requirements.has_feature_flags)
        image.feature_flags = requirements.feature_flags;

    const compat_result abi_compat =
        proto_abi_version_compat(image.bytecode_ir_codec_version);
    if (abi_compat == compat_result::TooNew)
        return fail(error, embed_error_kind::Fingerprint,
                    "embedded image requires a newer runtime (BytecodeIr ABI " +
                        std::to_string((unsigned)image.bytecode_ir_codec_version) +
                        ")");
    if (abi_compat == compat_result::TooOld)
        return fail(error, embed_error_kind::Fingerprint,
                    "embedded image BytecodeIr ABI is no longer supported");
    const compat_result requirements_compat = check_compat_requirements(
        requirements, image.bytecode_ir_codec_version,
        kMinSupportedProtoAbiVersion, kProtoAbiVersion);
    if (requirements_compat == compat_result::TooNew)
        return fail(error, embed_error_kind::Fingerprint,
                    "embedded image requires a newer runtime (BytecodeIr ABI " +
                        std::to_string((unsigned)embed_image_effective_min_reader_version(
                            image)) +
                        " or feature flags)");
    if (requirements_compat == compat_result::TooOld)
        return fail(error, embed_error_kind::Fingerprint,
                    "embedded image BytecodeIr ABI is no longer supported");
    if (!embed_image_fingerprint_matches(image, expected))
        return fail(error, embed_error_kind::Fingerprint,
                    "embedded image fingerprint mismatch (profile)");

    const std::string_view stored_payload = body.substr(header_size);
    std::string payload;
    if (image.compressed) {
#ifdef SKI_ENABLE_ZLIB
        payload.assign(payload_total, '\0');
        uLongf destination = (uLongf)payload_total;
        const int status =
            uncompress((Bytef *)payload.data(), &destination,
                       (const Bytef *)stored_payload.data(),
                       (uLong)stored_payload.size());
        if (status != Z_OK || (std::size_t)destination != payload_total)
            return fail(error, embed_error_kind::Checksum,
                        "invalid compressed embedded image payload");
#else
        return fail(error, embed_error_kind::Format,
                    "compressed embedded image is not supported by this build");
#endif
    } else {
        if (stored_payload.size() != payload_total)
            return fail(error, embed_error_kind::Truncated,
                        "embedded image payload size mismatch");
        payload.assign(stored_payload.data(), stored_payload.size());
    }
    image.payload_storage = std::make_unique<std::string>(std::move(payload));
    std::size_t offset = 0;
    for (std::size_t i = 0; i < image.modules.size(); ++i) {
        image.modules[i].payload = std::string_view(
            image.payload_storage->data() + offset, module_sizes[i]);
        offset += module_sizes[i];
    }

    if (verify_protos) {
#ifndef SKI_NATIVE_AOT_RUNTIME
        for (const std::string &proto_payload : image.entry_irs) {
            std::shared_ptr<ski::bc::BytecodeIr> ir;
            std::string decode_error;
            if (!ski_vm_decode_proto_payload(proto_payload, ir,
                                             decode_error))
                return fail(error, embed_error_kind::Payload,
                            "invalid embedded entry BytecodeIr: " + decode_error);
        }
        for (const embed_image_module &module : image.modules) {
            std::shared_ptr<ski::bc::BytecodeIr> ir;
            std::string decode_error;
            if (!ski_vm_decode_proto_payload(module.payload, ir,
                                             decode_error))
                return fail(error, embed_error_kind::Payload,
                            "invalid embedded module BytecodeIr " + module.path +
                                ": " + decode_error);
        }
#else
        (void)verify_protos;
#endif
    }
    return true;
}

bool read_embed_image_file(const std::string &path,
                           const embed_runtime_profile &expected,
                           embed_image &image, embed_error &error,
                           bool verify_protos) {
    std::string data;
    std::string read_error;
    if (!platform_read_file(path, data, read_error))
        return fail(error, embed_error_kind::Output, read_error);
    return decode_embed_image(data, expected, image, error, verify_protos);
}

bool write_embed_image_file(const std::string &path, const std::string &bytes,
                            embed_error &error) {
    error = embed_error{};
    std::string write_error;
    if (!platform_write_file(path, bytes, false, write_error))
        return fail(error, embed_error_kind::Output, write_error);
    return true;
}

} // namespace store
} // namespace bc
} // namespace ski
