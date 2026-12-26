#ifndef SKI_AOT_COMPILE_H
#define SKI_AOT_COMPILE_H

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace ski {
namespace bc {
struct BytecodeIr;
namespace store {
struct application_image;
struct embed_image;
} // namespace store
} // namespace bc
namespace aot {

struct native_compile_result {
    std::string object_bytes;
    std::vector<std::array<std::uint8_t, 16>> entry_ids;
    std::vector<std::array<std::uint8_t, 16>> module_ids;
};

/* Lower every reachable function in an application image to one relocatable
 * native object and return the code ids for entry statements and modules. */
bool compile_application_image_to_native(
    const ski::bc::store::application_image &image,
    native_compile_result &result, std::string &error);

/* Same compilation path for a decoded .skie embedded image. */
bool compile_embed_image_to_native(
    const ski::bc::store::embed_image &image,
    native_compile_result &result, std::string &error);

} // namespace aot
} // namespace ski

#endif
