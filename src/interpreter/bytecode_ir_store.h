#ifndef SKI_BYTECODE_IR_STORE_H
#define SKI_BYTECODE_IR_STORE_H

#include "bytecode_compat.h"

#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace ski {
namespace bc {
namespace store {

/* Layout version of the on-disk artifact.  Bump on any byte layout change;
 * there is no backward compatibility. */
inline constexpr uint16_t kFormatVersion = 1u;
/* Value/bytecode ABI generation.  Bump when the runtime value layout or the
 * opcode set changes in a way that invalidates compiled Protos. */
inline constexpr uint32_t kRuntimeAbiVersion = 3u;
/* Portable ABI version of compiled Protos, stored in the
 * bytecode_ir_codec_version header field.  It must only change when Protos become
 * invalid on every platform (opcode set, codec layout, VM semantics), never
 * for pointer width, endianness, compiler or feature differences: .skim
 * application images are meant to run on any platform. */
inline constexpr uint32_t kProtoAbiVersion = kRuntimeAbiVersion * 1000u + 10u;
/* Oldest BytecodeIr ABI a current runtime still reads.  A new codec version
 * may only bump kProtoAbiVersion while keeping decoding for every supported
 * version; raise this floor only when dropping an older decoder.  The v0.3.0
 * compatibility baseline starts at kProtoAbiVersion. */
inline constexpr uint32_t kMinSupportedProtoAbiVersion = kProtoAbiVersion;

inline compat_result proto_abi_version_compat(uint32_t version) {
    return check_supported_version(version, kMinSupportedProtoAbiVersion,
                                   kProtoAbiVersion);
}

/* Fingerprint of the embedded standard library.  It is derived from the
 * actual lib/std sources at build time (cmake/std_fingerprint.cmake), so any
 * std edit invalidates cached artifacts instead of hitting a stale entry. */
uint32_t std_fingerprint();

inline constexpr uint32_t kFlagStripSource = 1u << 0;

/* `SKI_BC_CACHE`: off (default), read, or readwrite. */
enum class cache_mode { off, read, readwrite };
bool parse_cache_mode(const char *text, cache_mode &mode);
cache_mode current_cache_mode();

enum class Section : uint32_t {
    Strings = 1,
    Types = 2,
    Constants = 3,
    Protos = 4,
    Packages = 5,
    SourceMap = 6,
};

struct section_entry {
    Section id = Section::Protos;
    uint32_t offset = 0;
    uint32_t size = 0;
};

/* Fingerprint fields stored at the start of every artifact. */
struct artifact_header {
    uint32_t format_version = kFormatVersion;
    uint32_t flags = 0;
    uint32_t runtime_abi_hash = 0;
    uint32_t bytecode_ir_codec_version = 1;
    uint32_t typecheck_mode = 0;
    uint64_t build_id = 0;
    uint32_t dep_closure_hash = 0;
    uint32_t std_hash = 0;
    uint32_t compiler_hash = 0;
    std::string platform_key;
    std::vector<section_entry> sections;
};

/* Fingerprint of the running runtime, compared against an artifact. */
struct runtime_profile {
    uint32_t runtime_abi_hash = 0;
    uint32_t compiler_hash = 0;
    uint32_t std_hash = 0;
    std::string platform_key;
};

runtime_profile current_runtime_profile();

/* Fill the fingerprint fields of a header from the running runtime. */
void apply_runtime_profile(artifact_header &header);

/* Compare the fingerprint fields of two headers (sections and dependency
 * hashes that are zero in `expected` are ignored). */
bool fingerprint_matches(const artifact_header &header,
                         const artifact_header &expected);

/* Portable comparison used for application images: only the format, portable
 * BytecodeIr ABI version and std content fingerprint must agree, so a .skim built
 * on one platform runs on any other. */
bool image_fingerprint_matches(const artifact_header &header,
                               const artifact_header &expected);

/* Stable content key of an artifact's fingerprint fields. */
std::string artifact_key(const artifact_header &header);

/* Path of an artifact below the module cache:
 * <cache>/bc/<module path>/<version>/<key>.skibc */
std::string artifact_path(const std::string &module_path,
                          const std::string &version,
                          const std::string &key);

/* Encode a full artifact: header with section table, section bytes, and a
 * raw SHA-256 trailer over everything before it. */
bool encode_artifact(
    const artifact_header &header,
    const std::vector<std::pair<Section, std::string>> &sections,
    std::string &output, std::string &error);

/* Decode and validate an artifact against the fingerprint fields in
 * `expected`.  Returns false for a corrupted, truncated or mismatched
 * artifact; callers treat that as a cache miss. */
bool decode_artifact(
    const std::string &data, const artifact_header &expected,
    artifact_header &header,
    std::vector<std::pair<Section, std::string>> &sections,
    std::string &error);

/* Read an artifact from disk.  A missing, unreadable or mismatched file is
 * an ordinary cache miss and returns false. */
bool read_artifact(const std::string &path, const artifact_header &expected,
                   artifact_header &header,
                   std::vector<std::pair<Section, std::string>> &sections,
                   std::string &error);

/* Atomically write an artifact file (temporary file plus rename). */
bool write_artifact(const std::string &path, const std::string &data,
                    std::string &error);

/* Hash the source dependency closure of a module directory. */
bool dependency_hash(const std::string &directory, std::uint32_t &hash,
                     std::string &error);

/* Fill a header for a module source directory (runtime profile plus the
 * dependency-closure hash). */
bool module_header(const std::string &directory,
                   std::uint32_t typecheck_mode, artifact_header &header,
                   std::string &error);

/* Read a module artifact: compute the fingerprint, key and path, then
 * decode it.  Any failure is an ordinary cache miss. */
bool load_module_artifact(
    const std::string &module_path, const std::string &version,
    const std::string &directory, std::uint32_t typecheck_mode,
    artifact_header &header,
    std::vector<std::pair<Section, std::string>> &sections,
    std::string &error);

/* Per-package slot used while a package is being parsed: the write path
 * records the compiled BytecodeIr here and publishes it only after a successful
 * parse. */
struct cache_slot {
    bool write = false;
    std::string path;
    artifact_header header;
    std::string pending;
};

void push_cache_slot(cache_slot slot);
void pop_cache_slot();
cache_slot *active_cache_slot();

/* Optional in-memory sink for compiled artifacts.  When installed, a
 * successful parse hands its BytecodeIr payload to the sink instead of writing a
 * .skibc file (used by image builds to skip the disk round trip). */
using artifact_sink = std::function<void(
    const std::string &module_path, const std::string &version,
    const std::string &source_name, const artifact_header &header,
    const std::string &irs)>;
void set_artifact_sink(artifact_sink sink);
artifact_sink *active_artifact_sink();

} // namespace store
} // namespace bc
} // namespace ski

#endif
