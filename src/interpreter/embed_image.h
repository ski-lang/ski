#ifndef SKI_EMBED_IMAGE_H
#define SKI_EMBED_IMAGE_H

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace ski {
namespace bc {
namespace store {

/* Embedded application image (.skie): bytecode-only, single-file, portable
 * across platform architectures, with no runtime and no source text.  The
 * on-disk layout is frozen in docs/embed-aot-spec.md. */
inline constexpr std::uint16_t kEmbedImageFormatVersion = 2u;
/* v0.3.0 compatibility baseline: a reader supports [min, current] container
 * versions and must keep decoding older versions in this range. */
inline constexpr std::uint16_t kMinSupportedEmbedImageFormatVersion = 2u;
inline constexpr char kEmbedImageMagic[] = {'S', 'K', 'I', 'E', 'M', 'B'};
inline constexpr const char *kEmbedImageExtension = ".skie";

inline constexpr std::size_t kEmbedMaxHeaderSize = 64u * 1024u * 1024u;
inline constexpr std::size_t kEmbedMaxPayloadSize = 512u * 1024u * 1024u;
inline constexpr std::uint32_t kEmbedMaxCount = 1000000u;

/* Prebuilt runtime container: [skie bytes][u64 size LE][SKIPSKIE]. */
inline constexpr char kPackedSkiEmbedMagic[] = {'S', 'K', 'I', 'P', 'S', 'K',
                                                 'I', 'E'};
inline constexpr std::size_t kPackedSkiEmbedTrailerSize = 16;

inline constexpr std::uint32_t kEmbedFlagCompressed = 1u << 0;

enum class embed_profile : std::uint8_t {
    Embed = 0,
    App = 1,
    Full = 2,
};

enum class embed_error_kind {
    None,
    Format,
    Truncated,
    Limit,
    Checksum,
    Fingerprint,
    Payload,
    NativeUnsupported,
    Toolchain,
    Runtime,
    Link,
    Deps,
    Output,
};

const char *embed_error_kind_name(embed_error_kind kind);
const char *embed_profile_name(std::uint8_t profile);
bool parse_embed_profile(const std::string &name, std::uint8_t &profile);

struct embed_error {
    embed_error_kind kind = embed_error_kind::None;
    std::string message;
};

struct embed_image_module {
    std::string path;
    std::string version;
    std::string key;
    std::string source_name;
    /* Slice of embed_image::payload_storage after decode. */
    std::string_view payload;
};

struct embed_image {
    std::uint16_t format_version = kEmbedImageFormatVersion;
    std::uint32_t runtime_abi_hash = 0;
    std::uint32_t bytecode_ir_codec_version = 0;
    std::uint32_t std_fingerprint = 0;
    std::uint8_t profile = 0;
    std::uint32_t typecheck_mode = 0;
    std::uint64_t build_id = 0;
    /* Required reader BytecodeIr ABI (0 = legacy image, fall back to
     * bytecode_ir_codec_version) and required feature bits. */
    std::uint32_t min_reader_version = 0;
    std::uint32_t feature_flags = 0;
    std::string source_name;
    std::string entry_name;
    std::uint32_t line_count = 0;
    std::vector<std::string> entry_irs;
    std::vector<embed_image_module> modules;
    /* Owns every embed_image_module::payload slice. */
    std::unique_ptr<std::string> payload_storage;
    bool compressed = false;
};

inline std::uint32_t
embed_image_effective_min_reader_version(const embed_image &image) {
    return image.min_reader_version != 0 ? image.min_reader_version
                                         : image.bytecode_ir_codec_version;
}

/* Portable compatibility fields for a .skie image.  `std_fingerprint` is
 * diagnostic/manifest metadata; image compatibility uses the BytecodeIr ABI
 * range, container format range, min_reader_version and feature flags. */
struct embed_runtime_profile {
    std::uint32_t bytecode_ir_codec_version = 0;
    std::uint32_t std_fingerprint = 0;
    std::uint8_t profile = 0;
};

embed_runtime_profile current_embed_runtime_profile();
void apply_embed_runtime_profile(embed_image &image);
bool embed_image_fingerprint_matches(const embed_image &image,
                                     const embed_runtime_profile &expected);

bool encode_embed_image(const embed_image &image, bool compress,
                        std::string &output, embed_error &error);
bool decode_embed_image(std::string_view data,
                        const embed_runtime_profile &expected,
                        embed_image &image, embed_error &error,
                        bool verify_protos = true);
bool read_embed_image_file(const std::string &path,
                           const embed_runtime_profile &expected,
                           embed_image &image, embed_error &error,
                           bool verify_protos = true);
bool write_embed_image_file(const std::string &path, const std::string &bytes,
                            embed_error &error);

} // namespace store
} // namespace bc
} // namespace ski

#endif
