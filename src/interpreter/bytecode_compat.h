#ifndef SKI_BYTECODE_COMPAT_H
#define SKI_BYTECODE_COMPAT_H

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace ski {
namespace bc {

/*
 * Bytecode compatibility contract (v0.3.0 baseline)
 *
 * - .skim v10, .skie v2 and BytecodeIr ABI 3010 are the frozen baseline.
 * - A runtime must keep decoding every version in
 *   [min_supported, current] for each versioned surface.  Raising `current`
 *   is only allowed while the decoder still accepts the older range.
 * - Unknown required extensions/flags signal that an artifact needs a newer
 *   runtime (too_new); unknown optional extensions are skipped.
 * - std_fingerprint on shipped images is diagnostic metadata only.  The
 *   compiled std modules travel inside the image, so ordinary std content
 *   changes must not reject an otherwise compatible image.  The ephemeral
 *   .skibc cache keeps its strict fingerprint (cache miss just rebuilds).
 */
enum class compat_result {
    Ok,
    TooOld,
    TooNew,
    Malformed,
};

inline constexpr uint8_t kCompatExtRequiredFlag = 0x80u;
inline constexpr uint8_t kCompatExtMinReaderVersion = 1u;
inline constexpr uint8_t kCompatExtFeatureFlags = 2u;
inline constexpr uint32_t kKnownFeatureFlags = 0u;
inline constexpr uint32_t kCompatMaxExtensions = 1000000u;

struct bytecode_requirements {
    uint32_t min_reader_version = 0;
    uint32_t feature_flags = 0;
    bool has_min_reader_version = false;
    bool has_feature_flags = false;
};

inline uint32_t compat_effective_min_reader_version(
    const bytecode_requirements &req, uint32_t fallback) {
    return req.has_min_reader_version ? req.min_reader_version : fallback;
}

inline compat_result check_supported_version(uint32_t version,
                                             uint32_t min_supported,
                                             uint32_t current) {
    if (version < min_supported)
        return compat_result::TooOld;
    if (version > current)
        return compat_result::TooNew;
    return compat_result::Ok;
}

inline compat_result check_feature_flags(uint32_t flags) {
    return (flags & ~kKnownFeatureFlags) != 0 ? compat_result::TooNew
                                              : compat_result::Ok;
}

inline uint32_t read_compat_u32(std::string_view bytes, std::size_t offset) {
    return static_cast<uint32_t>(static_cast<unsigned char>(bytes[offset])) |
           (static_cast<uint32_t>(
                static_cast<unsigned char>(bytes[offset + 1]))
            << 8) |
           (static_cast<uint32_t>(
                static_cast<unsigned char>(bytes[offset + 2]))
            << 16) |
           (static_cast<uint32_t>(
                static_cast<unsigned char>(bytes[offset + 3]))
            << 24);
}

inline void append_compat_u32(std::string &out, uint32_t value) {
    out.push_back(static_cast<char>(value & 0xFFu));
    out.push_back(static_cast<char>((value >> 8) & 0xFFu));
    out.push_back(static_cast<char>((value >> 16) & 0xFFu));
    out.push_back(static_cast<char>((value >> 24) & 0xFFu));
}

/*
 * Header/payload extension block, appended after the positional fields:
 *
 *   magic[4]       "BCX1"
 *   u32            entry_count
 *   entry[count]:
 *     u8           tag (bit 0x80 = required if unknown)
 *     u32          payload_size
 *     bytes        payload
 *
 * Known tags: 1 => u32 min_reader_version, 2 => u32 feature_flags.
 * A block is optional; legacy v10/v2 artifacts have none and use their
 * bytecode_ir_codec_version as the effective min reader version.
 */
inline std::string make_compat_extension_block(const bytecode_requirements &req) {
    if (!req.has_min_reader_version && !req.has_feature_flags)
        return std::string();
    std::string out;
    out.append("BCX1", 4);
    uint32_t count = 0;
    if (req.has_min_reader_version)
        ++count;
    if (req.has_feature_flags)
        ++count;
    append_compat_u32(out, count);
    if (req.has_min_reader_version) {
        out.push_back(static_cast<char>(kCompatExtMinReaderVersion));
        append_compat_u32(out, 4);
        append_compat_u32(out, req.min_reader_version);
    }
    if (req.has_feature_flags) {
        out.push_back(static_cast<char>(kCompatExtFeatureFlags));
        append_compat_u32(out, 4);
        append_compat_u32(out, req.feature_flags);
    }
    return out;
}

/*
 * Parse a block in bytes[offset, end_offset).  An empty block (offset ==
 * end_offset) is valid and means "legacy format, no extensions".  Returns
 * false on malformed data or an unknown required extension (result TooNew).
 */
inline bool parse_compat_extension_block(std::string_view bytes,
                                         std::size_t offset,
                                         std::size_t end_offset,
                                         bytecode_requirements &req,
                                         compat_result &result,
                                         std::string &error) {
    req = bytecode_requirements{};
    result = compat_result::Ok;
    if (offset > end_offset || end_offset > bytes.size()) {
        result = compat_result::Malformed;
        error = "invalid compatibility extension bounds";
        return false;
    }
    if (offset == end_offset)
        return true;
    if (end_offset - offset < 8 ||
        bytes.substr(offset, 4) != std::string_view("BCX1")) {
        result = compat_result::Malformed;
        error = "invalid compatibility extension header";
        return false;
    }
    std::size_t pos = offset + 4;
    const uint32_t count = read_compat_u32(bytes, pos);
    pos += 4;
    if (count > kCompatMaxExtensions) {
        result = compat_result::Malformed;
        error = "too many compatibility extensions";
        return false;
    }
    for (uint32_t i = 0; i < count; ++i) {
        if (end_offset - pos < 5) {
            result = compat_result::Malformed;
            error = "truncated compatibility extension";
            return false;
        }
        const uint8_t tag = static_cast<uint8_t>(
            static_cast<unsigned char>(bytes[pos++]));
        const uint32_t payload_size = read_compat_u32(bytes, pos);
        pos += 4;
        if (payload_size > end_offset - pos) {
            result = compat_result::Malformed;
            error = "truncated compatibility extension payload";
            return false;
        }
        const std::string_view payload = bytes.substr(pos, payload_size);
        pos += payload_size;
        const uint8_t base = tag & static_cast<uint8_t>(~kCompatExtRequiredFlag);
        const bool required = (tag & kCompatExtRequiredFlag) != 0;
        if (base == kCompatExtMinReaderVersion) {
            if (payload_size != 4 || req.has_min_reader_version) {
                result = compat_result::Malformed;
                error = "invalid min reader version extension";
                return false;
            }
            req.min_reader_version = read_compat_u32(payload, 0);
            req.has_min_reader_version = true;
        } else if (base == kCompatExtFeatureFlags) {
            if (payload_size != 4 || req.has_feature_flags) {
                result = compat_result::Malformed;
                error = "invalid feature flags extension";
                return false;
            }
            req.feature_flags = read_compat_u32(payload, 0);
            req.has_feature_flags = true;
        } else if (required) {
            result = compat_result::TooNew;
            error = "bytecode artifact requires a newer runtime extension";
            return false;
        }
        /* Unknown optional extensions are intentionally ignored. */
    }
    if (pos != end_offset) {
        result = compat_result::Malformed;
        error = "trailing bytes in compatibility extension block";
        return false;
    }
    return true;
}

/*
 * Validate artifact requirements against the runtime's supported bytecode
 * ABI range.  `fallback_min_reader` is used for legacy artifacts without an
 * explicit min_reader_version extension (the header's codec version).
 */
inline compat_result check_compat_requirements(
    const bytecode_requirements &req, uint32_t fallback_min_reader,
    uint32_t min_supported_abi, uint32_t current_abi) {
    const uint32_t min_reader =
        compat_effective_min_reader_version(req, fallback_min_reader);
    const compat_result version_result =
        check_supported_version(min_reader, min_supported_abi, current_abi);
    if (version_result != compat_result::Ok)
        return version_result;
    return check_feature_flags(req.feature_flags);
}

} // namespace bc
} // namespace ski

#endif
