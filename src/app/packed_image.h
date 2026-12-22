#ifndef SKI_APP_PACKED_IMAGE_H
#define SKI_APP_PACKED_IMAGE_H

#include <string>

namespace ski {
namespace app {

/* Read the image appended to the running executable, if any.  A standalone
 * deployment is the runtime with [image][u64 size][SKIPKIMG] appended. */
bool read_packed_image(std::string &bytes);

} // namespace app
} // namespace ski

#endif
