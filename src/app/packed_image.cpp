#include "packed_image.h"

#include "image_store.h"
#include "platform.h"

#include <cstdint>
#include <cstring>
#include <fstream>

namespace ski {
namespace app {

bool read_packed_image(std::string &bytes) {
    bytes.clear();
    const std::string executable = platform_executable_path();
    if (executable.empty())
        return false;
    std::ifstream in(executable, std::ios::binary);
    if (!in)
        return false;
    in.seekg(0, std::ios::end);
    const std::streamoff total = in.tellg();
    if (total < (std::streamoff)bc::store::kPackedTrailerSize)
        return false;
    char trailer[bc::store::kPackedTrailerSize] = {};
    in.seekg(total - (std::streamoff)bc::store::kPackedTrailerSize);
    if (!in.read(trailer, sizeof(trailer)))
        return false;
    if (std::memcmp(trailer + 8, bc::store::kPackedMagic, 8) != 0)
        return false;
    std::uint64_t size = 0;
    for (int i = 0; i < 8; ++i)
        size |= (std::uint64_t)(unsigned char)trailer[i] << (8 * i);
    if (size > (std::uint64_t)(total - (std::streamoff)bc::store::kPackedTrailerSize))
        return false;
    /* Match the application image size limit so a corrupted trailer cannot
     * request an unbounded allocation. */
    constexpr std::uint64_t kMaxPackedImage = 2ull * 1024 * 1024 * 1024;
    if (size > kMaxPackedImage)
        return false;
    in.clear();
    in.seekg(total - (std::streamoff)bc::store::kPackedTrailerSize -
             (std::streamoff)size);
    bytes.resize((std::size_t)size);
    return size == 0 ||
           (bool)in.read(bytes.data(), (std::streamsize)size);
}

} // namespace app
} // namespace ski
