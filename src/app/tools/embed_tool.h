#ifndef SKI_EMBED_TOOL_H
#define SKI_EMBED_TOOL_H

#include "embed_image.h"
#include "typecheck.h"

#include <string>
#include <vector>

namespace ski {
namespace embed {

struct build_image_result {
    int status = 0;
    int exit_code = 1;
    ski::bc::store::embed_image image;
    std::string bytes;
    ski::bc::store::embed_error error;
};

/* Build a .skie bytecode image completely in memory.  Used by both
 * `ski embed build` (which writes the bytes) and `ski embed pack`. */
int build_image_memory(const std::string &entry,
                       const std::string &entry_name, bool compress,
                       ski::typecheck::Mode mode,
                       const std::vector<std::string> &forwarded,
                       build_image_result &out);

} // namespace embed
} // namespace ski

int run_embed_tool(const std::vector<std::string> &args,
                   const std::string &program);

#endif
