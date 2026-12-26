#ifndef SKI_APP_PACKED_IMAGE_H
#define SKI_APP_PACKED_IMAGE_H

#include <cstddef>
#include <string_view>

namespace ski {
namespace app {

/* Read-only mapping of a binary with an appended payload.
 * Layout: [payload][u64 size LE][8-byte magic]. */
class packed_image {
  public:
    packed_image() = default;
    ~packed_image();
    packed_image(packed_image &&other) noexcept;
    packed_image &operator=(packed_image &&other) noexcept;
    packed_image(const packed_image &) = delete;
    packed_image &operator=(const packed_image &) = delete;

    /* Map the running executable and locate the appended image.  Returns
     * false (and releases the mapping) when no image is attached. */
    bool open();
    /* Locate an appended payload in an arbitrary file. */
    bool open_file(const std::string &path, const char *magic,
                   std::size_t trailer_size);
    bool valid() const { return data_ != nullptr; }
    const char *data() const { return data_; }
    std::size_t size() const { return size_; }
    std::string_view view() const {
        return data_ == nullptr ? std::string_view()
                                : std::string_view(data_, size_);
    }

  private:
    void close();

    char *mapping_ = nullptr;
    std::size_t mapping_size_ = 0;
    const char *data_ = nullptr;
    std::size_t size_ = 0;
#if defined(_WIN32)
    void *file_handle_ = nullptr;
    void *mapping_handle_ = nullptr;
#endif
};

} // namespace app
} // namespace ski

#endif
