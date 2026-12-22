#include "image_store.h"

#include "sha256.h"
#include "thread_transfer_codec.h"

#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>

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

void write_image_header(transfer_codec::writer &out,
                        const application_image &image,
                        std::uint16_t header_size, std::uint32_t flags) {
    out.raw(std::string(kImageMagic, sizeof(kImageMagic)));
    out.u16(kImageFormatVersion);
    out.u16(header_size);
    out.u32(flags);
    out.u32(image.fingerprint.runtime_abi_hash);
    out.u32(image.fingerprint.proto_codec_version);
    out.u32(image.fingerprint.typecheck_mode);
    out.u64(image.fingerprint.build_id);
    out.u32(image.fingerprint.std_hash);
    out.u32(image.fingerprint.compiler_hash);
    out.str(image.fingerprint.platform_key);
    out.str(image.entry.source_name);
    out.str(image.entry.source);
    out.u32((std::uint32_t)image.modules.size());
    for (const image_module &module : image.modules) {
        out.str(module.path);
        out.str(module.version);
        out.str(module.key);
        out.u32((std::uint32_t)module.artifact.size());
    }
}

} // namespace

bool encode_image(const application_image &image,
                  const image_encode_options &options, std::string &output,
                  std::string &error) {
    output.clear();
    error.clear();
    if (image.modules.size() > kMaxModules)
        return fail(error, "too many modules in application image");
#ifdef SKI_ENABLE_ZLIB
    const std::uint32_t flags =
        options.compress ? kImageFlagCompressed : 0u;
#else
    if (options.compress)
        return fail(error,
                    "application image compression is not available in "
                    "this build");
    const std::uint32_t flags = 0u;
#endif
    transfer_codec::writer probe;
    write_image_header(probe, image, 0, flags);
    if (probe.data.size() > std::numeric_limits<std::uint16_t>::max())
        return fail(error, "application image header is too large");
    transfer_codec::writer out;
    write_image_header(out, image, (std::uint16_t)probe.data.size(), flags);
    std::string payload;
    for (const image_module &module : image.modules) {
        if (module.artifact.size() >
            std::numeric_limits<std::uint32_t>::max())
            return fail(error, "application image module is too large");
        payload += module.artifact;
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

bool decode_image(const std::string &data,
                  const artifact_header &expected,
                  application_image &image, std::string &error) {
    image = application_image{};
    error.clear();
    constexpr std::size_t kTrailer = 32;
    if (data.size() < sizeof(kImageMagic) + kTrailer)
        return fail(error, "truncated application image");
    if (std::memcmp(data.data(), kImageMagic, sizeof(kImageMagic)) != 0)
        return fail(error, "invalid application image magic");
    const std::string body = data.substr(0, data.size() - kTrailer);
    const std::string trailer = data.substr(data.size() - kTrailer);
    if (ski_sha256_bytes(body) != trailer)
        return fail(error, "application image checksum mismatch");

    transfer_codec::reader in(body);
    in.pos = sizeof(kImageMagic);
    std::uint16_t format = 0;
    std::uint16_t header_size = 0;
    std::uint32_t flags = 0;
    artifact_header fingerprint;
    if (!in.u16(format) || !in.u16(header_size) || !in.u32(flags) ||
        !in.u32(fingerprint.runtime_abi_hash) ||
        !in.u32(fingerprint.proto_codec_version) ||
        !in.u32(fingerprint.typecheck_mode) ||
        !in.u64(fingerprint.build_id) || !in.u32(fingerprint.std_hash) ||
        !in.u32(fingerprint.compiler_hash) ||
        !in.str(fingerprint.platform_key) ||
        !in.str(image.entry.source_name) || !in.str(image.entry.source))
        return fail(error, "truncated application image header");
    if (format != kImageFormatVersion)
        return fail(error, "unsupported application image format");
    if ((flags & ~kImageFlagCompressed) != 0)
        return fail(error, "unknown application image flags");
    std::uint32_t module_count = 0;
    if (!in.u32(module_count) || module_count > kMaxModules)
        return fail(error, "invalid application image module count");
    std::vector<std::uint32_t> sizes;
    sizes.reserve(module_count);
    image.modules.reserve(module_count);
    std::uint64_t total = 0;
    for (std::uint32_t i = 0; i < module_count; ++i) {
        image_module module;
        std::uint32_t size = 0;
        if (!in.str(module.path) || !in.str(module.version) ||
            !in.str(module.key) || !in.u32(size))
            return fail(error, "truncated application image module table");
        total += size;
        sizes.push_back(size);
        image.modules.push_back(std::move(module));
    }
    if (in.pos != header_size)
        return fail(error, "application image header size mismatch");
    const std::size_t payload_size = body.size() - header_size;
    std::string artifacts;
    if (flags & kImageFlagCompressed) {
#ifdef SKI_ENABLE_ZLIB
        if (total > std::numeric_limits<std::size_t>::max())
            return fail(error, "application image payload is too large");
        artifacts.resize((std::size_t)total);
        uLongf destination = (uLongf)total;
        const int status = uncompress(
            (Bytef *)artifacts.data(), &destination,
            (const Bytef *)(body.data() + header_size),
            (uLong)payload_size);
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
        artifacts = body.substr(header_size);
    }
    std::size_t offset = 0;
    for (std::size_t i = 0; i < image.modules.size(); ++i) {
        image.modules[i].artifact = artifacts.substr(offset, sizes[i]);
        offset += sizes[i];
    }
    /* The embedded artifacts use the A0 layout version. */
    fingerprint.format_version = std::uint32_t(kFormatVersion);
    image.fingerprint = fingerprint;
    image.compressed = (flags & kImageFlagCompressed) != 0;
    if (!fingerprint_matches(image.fingerprint, expected))
        return fail(error, "application image fingerprint mismatch");
    return true;
}

bool read_image_file(const std::string &path,
                     const artifact_header &expected,
                     application_image &image, std::string &error) {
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
    return decode_image(data, expected, image, error);
}

bool write_image_file(const std::string &path, const std::string &data,
                      std::string &error) {
    return write_artifact(path, data, error);
}

} // namespace store
} // namespace bc
} // namespace ski
