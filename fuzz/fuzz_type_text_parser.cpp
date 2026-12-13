#include "type_text_parser.h"

#include "static_type.h"
#include "symbol.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, std::size_t size) {
    if (size > 16 * 1024)
        return 0;
    std::string text(reinterpret_cast<const char *>(data), size);
    std::vector<struct type_constraint *> types;
    std::string error;
    ski::typecheck::parse_type_list_text(text, "fuzz.ski", types, error);
    for (struct type_constraint *type : types)
        free_type_constraint(type);
    return 0;
}
