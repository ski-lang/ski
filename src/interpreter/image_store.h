#ifndef SKI_IMAGE_STORE_H
#define SKI_IMAGE_STORE_H

#include "proto_store.h"

#include <string>
#include <vector>

namespace ski {
namespace bc {
namespace store {

/* One module packed into an application image.  `artifact` is a complete A0
 * artifact (header, sections and trailer). */
struct image_module {
    std::string path;
    std::string version;
    std::string key;
    std::string artifact;
};

/* Entry script.  v1 keeps the source text because the frontend is part of the
 * standalone runtime. */
struct image_entry {
    std::string source_name;
    std::string source;
};

struct application_image {
    artifact_header fingerprint;
    image_entry entry;
    std::vector<image_module> modules;
    /* Set when the artifact payload was zlib-compressed. */
    bool compressed = false;
};

inline constexpr std::uint16_t kImageFormatVersion = 1u;
/* The artifact payload after the header is zlib-compressed. */
inline constexpr std::uint32_t kImageFlagCompressed = 1u << 0;

struct image_encode_options {
    bool compress = false;
};

bool encode_image(const application_image &image,
                  const image_encode_options &options,
                  std::string &output, std::string &error);
bool encode_image(const application_image &image, std::string &output,
                  std::string &error);
bool decode_image(const std::string &data,
                  const artifact_header &expected,
                  application_image &image, std::string &error);

bool read_image_file(const std::string &path,
                     const artifact_header &expected,
                     application_image &image, std::string &error);
bool write_image_file(const std::string &path, const std::string &data,
                      std::string &error);

} // namespace store
} // namespace bc
} // namespace ski

#endif
