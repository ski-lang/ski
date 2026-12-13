#include "http1_parser.h"

#include <cstddef>
#include <cstdint>
#include <string>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, std::size_t size) {
    if (size > 256 * 1024)
        return 0;

    http1::parser_options options;
    options.max_header_bytes = 32 * 1024;
    options.max_headers = 256;
    options.max_body_bytes = 64 * 1024;

    http1::parser request(true, options);
    request.execute(reinterpret_cast<const char *>(data), size);

    http1::parser response(false, options);
    response.execute(reinterpret_cast<const char *>(data), size);
    response.finish();
    return 0;
}
