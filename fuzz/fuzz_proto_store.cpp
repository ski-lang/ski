#include "image_store.h"
#include "bytecode_ir_store.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, std::size_t size) {
    if (size > 1024 * 1024)
        return 0;
    const std::string bytes(reinterpret_cast<const char *>(data), size);
    const ski::bc::store::artifact_header expected = {};
    std::string error;

    ski::bc::store::artifact_header header;
    std::vector<std::pair<ski::bc::store::Section, std::string>> sections;
    ski::bc::store::decode_artifact(bytes, expected, header, sections, error);

    ski::bc::store::application_image image;
    ski::bc::store::decode_image(bytes, expected, image, error);
    return 0;
}
