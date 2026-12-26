#include "packed_image.h"

#include "image_store.h"
#include "embed_image.h"
#include "path.h"
#include "platform.h"

#include <cstdint>
#include <cstring>
#include <filesystem>

#if defined(_WIN32)
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace ski {
namespace app {

namespace {

/* Match the application image size limit so a corrupted trailer cannot
 * address an unbounded region. */
constexpr std::uint64_t kMaxPackedImage = 2ull * 1024 * 1024 * 1024;

} // namespace

packed_image::~packed_image() { close(); }

packed_image::packed_image(packed_image &&other) noexcept
    : mapping_(other.mapping_), mapping_size_(other.mapping_size_),
      data_(other.data_), size_(other.size_)
#if defined(_WIN32)
      , file_handle_(other.file_handle_),
        mapping_handle_(other.mapping_handle_)
#endif
{
    other.mapping_ = nullptr;
    other.mapping_size_ = 0;
    other.data_ = nullptr;
    other.size_ = 0;
#if defined(_WIN32)
    other.file_handle_ = nullptr;
    other.mapping_handle_ = nullptr;
#endif
}

packed_image &packed_image::operator=(packed_image &&other) noexcept {
    if (this != &other) {
        close();
        mapping_ = other.mapping_;
        mapping_size_ = other.mapping_size_;
        data_ = other.data_;
        size_ = other.size_;
#if defined(_WIN32)
        file_handle_ = other.file_handle_;
        mapping_handle_ = other.mapping_handle_;
        other.file_handle_ = nullptr;
        other.mapping_handle_ = nullptr;
#endif
        other.mapping_ = nullptr;
        other.mapping_size_ = 0;
        other.data_ = nullptr;
        other.size_ = 0;
    }
    return *this;
}

void packed_image::close() {
    data_ = nullptr;
    size_ = 0;
#if defined(_WIN32)
    if (mapping_)
        UnmapViewOfFile(mapping_);
    mapping_ = nullptr;
    mapping_size_ = 0;
    if (mapping_handle_)
        CloseHandle((HANDLE)mapping_handle_);
    mapping_handle_ = nullptr;
    if (file_handle_)
        CloseHandle((HANDLE)file_handle_);
    file_handle_ = nullptr;
#else
    if (mapping_)
        munmap(mapping_, mapping_size_);
    mapping_ = nullptr;
    mapping_size_ = 0;
#endif
}

bool packed_image::open() {
    if (open_file(platform_executable_path(), bc::store::kPackedMagic,
                  bc::store::kPackedTrailerSize))
        return true;
    // Also accept appended .skie containers.
    return open_file(platform_executable_path(),
                     bc::store::kPackedSkiEmbedMagic,
                     bc::store::kPackedSkiEmbedTrailerSize);
}

bool packed_image::open_file(const std::string &executable, const char *magic,
                             std::size_t trailer_size) {
    close();
    if (executable.empty() || !magic || trailer_size < 16)
        return false;

#if defined(_WIN32)
    const std::filesystem::path path = ski::path_from_utf8(executable);
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ,
                              FILE_SHARE_READ | FILE_SHARE_WRITE |
                                  FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                              nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return false;
    LARGE_INTEGER file_size{};
    if (!GetFileSizeEx(file, &file_size) || file_size.QuadPart <= 0) {
        CloseHandle(file);
        return false;
    }
    HANDLE mapping =
        CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (!mapping) {
        CloseHandle(file);
        return false;
    }
    void *view = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0);
    if (!view) {
        CloseHandle(mapping);
        CloseHandle(file);
        return false;
    }
    file_handle_ = file;
    mapping_handle_ = mapping;
    mapping_ = static_cast<char *>(view);
    mapping_size_ = static_cast<std::size_t>(file_size.QuadPart);
#else
    const int descriptor =
        ::open(executable.c_str(), O_RDONLY | O_CLOEXEC);
    if (descriptor < 0)
        return false;
    struct stat info {};
    if (fstat(descriptor, &info) != 0 || info.st_size <= 0) {
        ::close(descriptor);
        return false;
    }
    void *view = mmap(nullptr, static_cast<std::size_t>(info.st_size),
                      PROT_READ, MAP_PRIVATE, descriptor, 0);
    ::close(descriptor);
    if (view == MAP_FAILED)
        return false;
    mapping_ = static_cast<char *>(view);
    mapping_size_ = static_cast<std::size_t>(info.st_size);
#endif

    if (mapping_size_ < trailer_size) {
        close();
        return false;
    }
    const unsigned char *trailer =
        reinterpret_cast<const unsigned char *>(mapping_) + mapping_size_ -
        trailer_size;
    if (std::memcmp(trailer + 8, magic, 8) != 0) {
        close();
        return false;
    }
    std::uint64_t size = 0;
    for (int i = 0; i < 8; ++i)
        size |= (std::uint64_t)trailer[i] << (8 * i);
    if (size > (std::uint64_t)(mapping_size_ - trailer_size) ||
        size > kMaxPackedImage) {
        close();
        return false;
    }
    data_ = mapping_ + (mapping_size_ - trailer_size - (std::size_t)size);
    size_ = (std::size_t)size;
    return true;
}

} // namespace app
} // namespace ski
