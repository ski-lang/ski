#include "embed_image.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, std::size_t size) {
    if (size > 2u * 1024u * 1024u)
        return 0;
    const ski::bc::store::embed_runtime_profile expected =
        ski::bc::store::current_embed_runtime_profile();
    ski::bc::store::embed_image image;
    ski::bc::store::embed_error error;
    ski::bc::store::decode_embed_image(
        std::string_view(reinterpret_cast<const char *>(data), size),
        expected, image, error, false);
    return 0;
}
