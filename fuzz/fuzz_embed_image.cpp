#include "embed_image.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, std::size_t size) {
    if (size > 2u * 1024u * 1024u)
        return 0;
    const ski::bc::store::embed_runtime_profile expected =
        ski::bc::store::current_embed_runtime_profile();
    ski::bc::store::embed_image image;
    ski::bc::store::embed_error error;
    const std::string_view input(reinterpret_cast<const char *>(data), size);
    const bool decoded = ski::bc::store::decode_embed_image(
        input, expected, image, error, true);
    if (!decoded)
        return 0;
    /* Round-trip valid images through the encoder when they are small enough
     * to keep the fuzzer fast; this also exercises re-encoded headers and
     * module payloads. */
    if (size <= 64u * 1024u) {
        std::string encoded;
        ski::bc::store::embed_error encode_error;
        if (ski::bc::store::encode_embed_image(image, false, encoded,
                                               encode_error)) {
            ski::bc::store::embed_image round_trip;
            ski::bc::store::decode_embed_image(encoded, expected, round_trip,
                                               encode_error, true);
        }
    }
    return 0;
}
