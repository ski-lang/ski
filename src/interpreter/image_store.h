#ifndef SKI_IMAGE_STORE_H
#define SKI_IMAGE_STORE_H

#include "bytecode_ir_store.h"

#include <array>
#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace ski {
namespace bc {
namespace store {

/* One module packed into an application image.  `payload` is the encoded
 * BytecodeIr graph (the Protos section of an A0 artifact); source-only modules
 * carry their source instead. */
struct image_module {
    std::string path;
    std::string version;
    std::string key;
    /* Exactly one of payload / source is set after a full decode.  A
     * metadata-only decode leaves both empty and reports `stored_kind` /
     * `stored_size` instead.  `payload` is a slice of
     * application_image::payload_storage; `source` owns its bytes. */
    std::string_view payload;
    std::string source;
    /* 1 = BytecodeIr payload, 2 = source text; 0 for builder-created modules. */
    std::uint8_t stored_kind = 0;
    std::uint32_t stored_size = 0;
    /* Source identity the module was compiled under (for example
     * "<std.nn>" or a script path).  Reinstalled while its BytecodeIr runs so
     * named types register against the same module. */
    std::string source_name{};
    /* Provider code id of the module's top-level BytecodeIr, when built with a
     * native provider. */
    std::array<std::uint8_t, 16> native_code_id{};
    bool has_native_code_id = false;
};

/* Entry script.  `irs` are the recorded top-level statement payloads in
 * execution order; `source` is optional for diagnostics and `line_count`
 * stays even when the source is stripped (instruction locations in the
 * Protos are the actual line table).  `source_size` / `ir_count` are
 * always decoded, so metadata-only loads still report them. */
struct image_entry {
    std::string source_name;
    /* Slice of application_image::payload_storage (empty when stripped). */
    std::string_view source;
    /* Entry statement payloads, in execution order, as slices of
     * application_image::payload_storage. */
    std::vector<std::string_view> irs;
    /* Parallel to irs when built with a native provider. */
    std::vector<std::array<std::uint8_t, 16>> native_code_ids;
    std::uint32_t source_size = 0;
    std::uint32_t ir_count = 0;
    std::uint32_t line_count = 0;
};

struct application_image {
    artifact_header fingerprint;
    image_entry entry;
    std::vector<image_module> modules;
    /* Owns every image_module::payload slice.  A pointer (not a value)
     * keeps the buffer address stable when the image is moved. */
    std::unique_ptr<std::string> payload_storage;
    /* Set when the artifact payload was zlib-compressed. */
    bool compressed = false;
    /* When true, package resolution must not fall back to the source tree
     * outside the image. */
    bool hermetic = true;
    /* Optional native code provider built from the image's Protos. */
    std::string native_provider;
    /* Required reader BytecodeIr ABI (0 = legacy image, fall back to
     * fingerprint.bytecode_ir_codec_version) and required feature bits. */
    std::uint32_t min_reader_version = 0;
    std::uint32_t feature_flags = 0;
};

inline constexpr std::uint16_t kImageFormatVersion = 10u;
/* v0.3.0 compatibility baseline: a reader supports [min, current] container
 * versions and must keep decoding older versions in this range. */
inline constexpr std::uint16_t kMinSupportedImageFormatVersion = 10u;

inline std::uint32_t
image_effective_min_reader_version(const application_image &image) {
    return image.min_reader_version != 0
               ? image.min_reader_version
               : image.fingerprint.bytecode_ir_codec_version;
}
/* Conventional extension of the slim deployment artifact (the image file
 * run by an installed `ski`).  Standalone deployments are executables. */
inline constexpr const char *kImageExtension = ".skim";
/* Standalone trailer: u64 image size (little endian) then this magic. */
inline constexpr char kPackedMagic[] = {'S', 'K', 'I', 'P', 'K', 'I', 'M',
                                       'G'};
inline constexpr std::size_t kPackedTrailerSize = 16;
/* The artifact payload after the header is zlib-compressed. */
inline constexpr std::uint32_t kImageFlagCompressed = 1u << 0;
/* Resolve only modules carried by the image (plus the runtime's own std). */
inline constexpr std::uint32_t kImageFlagHermetic = 1u << 1;

struct image_encode_options {
    bool compress = false;
};

bool encode_image(const application_image &image,
                  const image_encode_options &options,
                  std::string &output, std::string &error);
bool encode_image(const application_image &image, std::string &output,
                  std::string &error);
struct image_decode_options {
    /* When false, skip the payload buffer entirely: metadata (module table,
     * entry sizes) is decoded, but payload / source / irs stay empty and
     * compressed payloads are not decompressed. */
    bool load_payloads = true;
};

bool decode_image(std::string_view data,
                  const artifact_header &expected,
                  application_image &image, std::string &error,
                  const image_decode_options &options = image_decode_options{});

bool read_image_file(
    const std::string &path, const artifact_header &expected,
    application_image &image, std::string &error,
    const image_decode_options &options = image_decode_options{});
/* Lightweight header query for pack tooling: true when the image header
 * carries a non-empty native provider section. */
bool image_has_native_provider(std::string_view data);
bool write_image_file(const std::string &path, const std::string &data,
                      std::string &error);

/* Image consulted by package resolution on this thread.  The caller keeps
 * the image alive while it is installed. */
void install_active_image(const application_image &image);
void uninstall_active_image();
/* Path of the image file installed on this thread, or empty for an
 * embedded/packed image. */
void set_active_image_path(const std::string &path);
const std::string &active_image_path();
bool image_active();
const application_image *active_image();
bool image_hermetic();
const image_module *find_image_module(const std::string &dotted);
/* Virtual source path for a source-only image module, or null.  The path is
 * never materialized on disk; module manifests are served from memory. */
const std::string *image_source_path(const std::string &dotted);
/* Manifest text of an image module addressed by its virtual source
 * directory, or null.  Used by the module manifest loader. */
const std::string *image_manifest_source(const std::string &directory);
/* Module addressed by a path below the virtual source root (for child
 * package resolution through a manifest). */
const image_module *find_image_module_by_source_file(
    const std::string &file);
/* Dotted module prefix for a directory below the virtual source root, or
 * empty when it is not part of the image source tree. */
std::string image_module_prefix(const std::string &directory);
/* Virtual source directory corresponding to a module path, for resolving
 * relative imports while a module payload executes. */
std::string image_module_directory(const std::string &dotted);
/* Nearest enclosing module that has a manifest, or `dotted` itself. */
std::string image_enclosing_module(const std::string &dotted);

} // namespace store
} // namespace bc
} // namespace ski

#endif
