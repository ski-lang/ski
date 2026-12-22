#ifndef SKI_IMAGE_STORE_H
#define SKI_IMAGE_STORE_H

#include "proto_store.h"

#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace ski {
namespace bc {
namespace store {

/* One module packed into an application image.  `payload` is the encoded
 * Proto graph (the Protos section of an A0 artifact); source-only modules
 * carry their source instead. */
struct image_module {
    std::string path;
    std::string version;
    std::string key;
    /* Exactly one of payload / source is set.  `payload` is a slice of
     * application_image::payload_storage; `source` owns its bytes. */
    std::string_view payload;
    std::string source;
};

/* Entry script.  `protos` are the recorded top-level statement payloads in
 * execution order; `source` is optional for diagnostics and `line_count`
 * stays even when the source is stripped (instruction locations in the
 * Protos are the actual line table). */
struct image_entry {
    std::string source_name;
    /* Slice of application_image::payload_storage (empty when stripped). */
    std::string_view source;
    /* Entry statement payloads, in execution order, as slices of
     * application_image::payload_storage. */
    std::vector<std::string_view> protos;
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
};

inline constexpr std::uint16_t kImageFormatVersion = 5u;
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
bool decode_image(std::string_view data,
                  const artifact_header &expected,
                  application_image &image, std::string &error);

bool read_image_file(const std::string &path,
                     const artifact_header &expected,
                     application_image &image, std::string &error);
bool write_image_file(const std::string &path, const std::string &data,
                      std::string &error);

/* Image consulted by package resolution on this thread.  The caller keeps
 * the image alive while it is installed. */
void install_active_image(const application_image &image);
void uninstall_active_image();
bool image_active();
const application_image *active_image();
bool image_hermetic();
const image_module *find_image_module(const std::string &dotted);
/* Materialized source path for a source-only image module, or null. */
const std::string *image_source_path(const std::string &dotted);
/* Module addressed by a path below the materialized source root (for child
 * package resolution through a manifest). */
const image_module *find_image_module_by_source_file(
    const std::string &file);
/* Dotted module prefix for a directory below the materialized source root,
 * or empty when it is not part of the image source tree. */
std::string image_module_prefix(const std::string &directory);
/* Nearest enclosing module that has a manifest, or `dotted` itself. */
std::string image_enclosing_module(const std::string &dotted);

} // namespace store
} // namespace bc
} // namespace ski

#endif
