#include "ski_device_backend.h"
#include "ski_tensor_view.h"
#include "tensor.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace {

struct ski_tensor_view_abi_layout {
    std::uint64_t size;
    std::uint64_t align;
    std::uint64_t abi_version;
    std::uint64_t struct_size;
    std::uint64_t dtype;
    std::uint64_t rank;
    std::uint64_t shape;
    std::uint64_t strides;
    std::uint64_t offset;
    std::uint64_t nbytes;
    std::uint64_t provider;
    std::uint64_t device_index;
    std::uint64_t flags;
    std::uint64_t data;
    std::uint64_t buffer_handle;
    std::uint64_t max_rank;
    std::uint64_t view_abi_version;
};

extern "C" ski_tensor_view_abi_layout ski_tensor_view_c_layout(void);
extern "C" int ski_device_backend_c_header_check(void);

int failures = 0;

void expect(bool condition, const char *message) {
    if (!condition) {
        std::fprintf(stderr, "tensor view ABI test failed: %s\n", message);
        ++failures;
    }
}

void expect_kind(const tensor_error &error, const char *kind,
                 const char *message) {
    if (!error.failed() || error.kind != kind) {
        std::fprintf(stderr,
                     "tensor view ABI test failed: %s (got '%s', want '%s')\n",
                     message, error.kind.c_str(), kind);
        ++failures;
    }
}

void test_c_cpp_layout_agreement() {
    const ski_tensor_view_abi_layout c = ski_tensor_view_c_layout();
    expect(c.size == sizeof(ski_tensor_view), "sizeof(ski_tensor_view)");
    expect(c.align == alignof(ski_tensor_view), "alignof(ski_tensor_view)");
    expect(c.abi_version == offsetof(ski_tensor_view, abi_version),
           "offsetof(abi_version)");
    expect(c.struct_size == offsetof(ski_tensor_view, struct_size),
           "offsetof(struct_size)");
    expect(c.dtype == offsetof(ski_tensor_view, dtype), "offsetof(dtype)");
    expect(c.rank == offsetof(ski_tensor_view, rank), "offsetof(rank)");
    expect(c.shape == offsetof(ski_tensor_view, shape), "offsetof(shape)");
    expect(c.strides == offsetof(ski_tensor_view, strides),
           "offsetof(strides)");
    expect(c.offset == offsetof(ski_tensor_view, offset), "offsetof(offset)");
    expect(c.nbytes == offsetof(ski_tensor_view, nbytes), "offsetof(nbytes)");
    expect(c.provider == offsetof(ski_tensor_view, provider),
           "offsetof(provider)");
    expect(c.device_index == offsetof(ski_tensor_view, device_index),
           "offsetof(device_index)");
    expect(c.flags == offsetof(ski_tensor_view, flags), "offsetof(flags)");
    expect(c.data == offsetof(ski_tensor_view, data), "offsetof(data)");
    expect(c.buffer_handle == offsetof(ski_tensor_view, buffer_handle),
           "offsetof(buffer_handle)");
    expect(c.max_rank == SKI_TENSOR_VIEW_MAX_RANK, "view max rank");
    expect(c.view_abi_version == SKI_TENSOR_VIEW_ABI_VERSION,
           "view ABI version");
    expect(SKI_TENSOR_VIEW_MAX_RANK == kMaxTensorRank,
           "view rank matches kMaxTensorRank");
    expect(SKI_TENSOR_VIEW_ABI_VERSION == 1u, "view ABI version is 1");
    expect(ski_device_backend_c_header_check() == 0,
           "device backend header compiles as C");
}

void test_buffer_kinds() {
    tensor_error error;
    std::shared_ptr<tensor_buffer> cpu =
        tensor_buffer::allocate(16, tensor_device_id{}, &error);
    expect(cpu != nullptr && !error.failed(), "cpu buffer allocate");
    expect(cpu->nbytes == 16 && cpu->device.provider == "cpu" &&
               cpu->device.index == 0,
           "cpu buffer metadata");
    expect(cpu->host_accessible() && cpu->writable(),
           "cpu buffer is host accessible writable");
    expect(cpu->host_data() != nullptr, "cpu buffer host data");
    expect(cpu->opaque_data() == cpu->host_data(), "cpu buffer opaque data");
    expect(cpu->owner != nullptr, "cpu buffer owns allocation");

    tensor_error device_error;
    tensor_device_id cuda;
    cuda.provider = "cuda";
    cuda.index = 0;
    std::shared_ptr<tensor_buffer> failed =
        tensor_buffer::allocate(16, cuda, &device_error);
    expect(failed == nullptr, "device allocate unavailable in CPU build");
    expect_kind(device_error, "tensor.device_unavailable",
                "device allocate error kind");

    int owner_value = 0;
    bool owner_freed = false;
    std::shared_ptr<void> owner(&owner_value, [&](void *) {
        owner_freed = true;
    });
    unsigned char storage_bytes[16] = {};
    tensor_error wrap_error;
    std::shared_ptr<tensor_buffer> readonly =
        tensor_buffer::wrap_host(16, tensor_device_id{}, owner,
                                 storage_bytes, true, &wrap_error);
    expect(readonly != nullptr && !wrap_error.failed(),
           "wrap_host readonly");
    expect(readonly->host_accessible() && !readonly->writable(),
           "readonly host buffer is not writable");
    expect(readonly->host_data() == storage_bytes,
           "wrapped host pointer is preserved");
    expect(readonly->opaque_data() == storage_bytes,
           "wrapped host opaque pointer");
    readonly.reset();
    expect(!owner_freed, "owner shared with local reference");
    owner.reset();
    expect(owner_freed, "custom deleter releases owner");

    std::shared_ptr<void> live_owner(new int(0));
    tensor_error bad_error;
    expect(tensor_buffer::wrap_host(1, tensor_device_id{}, nullptr,
                                    storage_bytes, false, &bad_error) ==
               nullptr,
           "wrap_host rejects null owner");
    expect_kind(bad_error, "tensor.invalid_value", "null owner error kind");
    bad_error = {};
    expect(tensor_buffer::wrap_host(1, tensor_device_id{}, live_owner,
                                    nullptr, false, &bad_error) == nullptr,
           "wrap_host rejects null host pointer");
    expect_kind(bad_error, "tensor.invalid_value",
                "null host pointer error kind");
    bad_error = {};
    expect(tensor_buffer::wrap_host(0, cuda, live_owner, nullptr, false,
                                    &bad_error) == nullptr,
           "wrap_host rejects non-cpu device");
    expect_kind(bad_error, "tensor.invalid_device",
                "wrap_host device error kind");

    void *fake_device = reinterpret_cast<void *>(static_cast<std::uintptr_t>(
        0x1000));
    tensor_error device_wrap_error;
    std::shared_ptr<tensor_buffer> device_buffer =
        tensor_buffer::wrap_device(32, cuda, live_owner, fake_device, false,
                                   &device_wrap_error);
    expect(device_buffer != nullptr && !device_wrap_error.failed(),
           "wrap_device succeeds");
    expect(device_buffer->nbytes == 32 &&
               device_buffer->device.provider == "cuda" &&
               device_buffer->device.index == 0,
           "device buffer metadata");
    expect(!device_buffer->host_accessible() &&
               !device_buffer->writable(),
           "device buffer is not host accessible or host writable");
    expect(device_buffer->host_data() == nullptr,
           "device buffer has no host data without synchronization");
    expect(device_buffer->opaque_data() == fake_device,
           "device buffer exposes opaque device handle");

    tensor_error bad_device_error;
    expect(tensor_buffer::wrap_device(8, tensor_device_id{}, live_owner,
                                      fake_device, false,
                                      &bad_device_error) == nullptr,
           "wrap_device rejects cpu");
    expect_kind(bad_device_error, "tensor.invalid_device",
                "wrap_device cpu error kind");
    bad_device_error = {};
    expect(tensor_buffer::wrap_device(8, cuda, live_owner, nullptr, false,
                                      &bad_device_error) == nullptr,
           "wrap_device rejects null device pointer");
    expect_kind(bad_device_error, "tensor.invalid_value",
                "wrap_device null pointer error kind");

    tensor_error empty_error;
    std::shared_ptr<tensor_buffer> empty =
        tensor_buffer::allocate(0, tensor_device_id{}, &empty_error);
    expect(empty != nullptr && !empty_error.failed(), "empty cpu buffer");
    expect(empty->host_accessible(), "empty cpu buffer is host accessible");
}

void test_cpu_storage_and_views() {
    tensor_error error;
    tensor_storage_ptr base =
        tensor_new_storage(TENSOR_F64, {2, 3}, &error);
    expect(base != nullptr && !error.failed(), "cpu storage create");
    expect(base->device.provider == "cpu" && base->buffer != nullptr,
           "cpu storage device and buffer");
    expect(base->buffer->nbytes == base->nbytes && base->nbytes == 48,
           "cpu storage buffer bytes");
    for (std::size_t i = 0; i < base->count(); ++i)
        expect(tensor_write_double(*base, i, static_cast<double>(i), &error),
               "write cpu value");

    ski_tensor_view base_view{};
    expect(tensor_view_from_storage(*base, &base_view, &error),
           "view base storage");
    expect(base_view.abi_version == SKI_TENSOR_VIEW_ABI_VERSION &&
               base_view.struct_size == sizeof(ski_tensor_view),
           "base view ABI fields");
    expect(base_view.dtype == static_cast<std::uint32_t>(TENSOR_F64) &&
               base_view.rank == 2 && base_view.shape[0] == 2 &&
               base_view.shape[1] == 3 && base_view.strides[0] == 3 &&
               base_view.strides[1] == 1,
           "base view shape and strides");
    expect(base_view.offset == 0 && base_view.nbytes == 48,
           "base view offset and byte extent");
    expect(base_view.provider != nullptr &&
               std::strcmp(base_view.provider, "cpu") == 0 &&
               base_view.device_index == 0,
           "base view device");
    expect((base_view.flags & SKI_TENSOR_VIEW_FLAG_HOST_ACCESSIBLE) != 0 &&
               (base_view.flags & SKI_TENSOR_VIEW_FLAG_CONTIGUOUS) != 0 &&
               (base_view.flags & SKI_TENSOR_VIEW_FLAG_READONLY) == 0 &&
               (base_view.flags & SKI_TENSOR_VIEW_FLAG_COMPLEX) == 0,
           "base view flags");
    expect(base_view.data == base->host_bytes(),
           "base view data pointer");
    expect(base_view.buffer_handle == base->buffer.get(),
           "base view buffer identity");

    /* Column slice [:, 1:3] is strided and shares buffer/device. */
    tensor_storage_ptr slice =
        tensor_make_view(base, {2, 2}, {3, 1}, 8, &error);
    expect(slice != nullptr && !error.failed(), "slice view create");
    expect(slice->buffer == base->buffer && slice->device.provider == "cpu",
           "slice shares buffer and device");
    ski_tensor_view slice_view{};
    expect(tensor_view_from_storage(*slice, &slice_view, &error),
           "view slice");
    expect(slice_view.offset == 8 && slice_view.shape[0] == 2 &&
               slice_view.shape[1] == 2 && slice_view.strides[0] == 3 &&
               slice_view.strides[1] == 1,
           "slice view layout");
    expect((slice_view.flags & SKI_TENSOR_VIEW_FLAG_HOST_ACCESSIBLE) != 0 &&
               (slice_view.flags & SKI_TENSOR_VIEW_FLAG_CONTIGUOUS) == 0,
           "slice view flags");
    expect(slice_view.buffer_handle == base_view.buffer_handle &&
               slice_view.data == base_view.data,
           "slice view shares underlying identity");
    expect(tensor_read_double(*slice, 0) == 1.0 &&
               tensor_read_double(*slice, 3) == 5.0,
           "slice reads logical row-major values");

    tensor_storage_ptr transposed = tensor_transpose_view(base, &error);
    expect(transposed != nullptr, "transpose view create");
    ski_tensor_view transpose_view{};
    expect(tensor_view_from_storage(*transposed, &transpose_view, &error),
           "view transpose");
    expect(transpose_view.shape[0] == 3 && transpose_view.shape[1] == 2 &&
               transpose_view.strides[0] == 1 &&
               transpose_view.strides[1] == 3 &&
               (transpose_view.flags & SKI_TENSOR_VIEW_FLAG_CONTIGUOUS) == 0,
           "transpose view metadata");
    expect(transposed->buffer == base->buffer, "transpose shares buffer");

    tensor_storage_ptr reshaped =
        tensor_reshape_view(base, {3, 2}, &error);
    expect(reshaped != nullptr, "reshape view create");
    ski_tensor_view reshape_view{};
    expect(tensor_view_from_storage(*reshaped, &reshape_view, &error),
           "view reshape");
    expect(reshape_view.shape[0] == 3 && reshape_view.shape[1] == 2 &&
               reshape_view.strides[0] == 2 &&
               reshape_view.strides[1] == 1 &&
               (reshape_view.flags & SKI_TENSOR_VIEW_FLAG_CONTIGUOUS) != 0,
           "reshape view metadata");
    expect(reshaped->buffer == base->buffer &&
               reshaped->device.provider == "cpu",
           "reshape preserves buffer and device");

    tensor_storage_ptr copy = tensor_contiguous_copy(base, &error);
    expect(copy != nullptr && copy->buffer != base->buffer,
           "contiguous copy detaches buffer");
    expect(copy->device.provider == "cpu" &&
               tensor_read_double(*copy, 5) == 5.0,
           "contiguous copy preserves device and values");
    tensor_storage_ptr converted =
        tensor_astype_copy(base, TENSOR_F32, &error);
    expect(converted != nullptr && converted->device.provider == "cpu" &&
               converted->buffer != base->buffer,
           "astype copy preserves cpu device");

    tensor_storage_ptr empty_storage =
        tensor_new_storage(TENSOR_I32, {0, 3}, &error);
    expect(empty_storage != nullptr &&
               empty_storage->host_accessible() &&
               empty_storage->count() == 0,
           "empty storage is host accessible");
    ski_tensor_view empty_view{};
    expect(tensor_view_from_storage(*empty_storage, &empty_view, &error),
           "view empty storage");
    expect(empty_view.rank == 2 && empty_view.shape[0] == 0 &&
               empty_view.shape[1] == 3 &&
               (empty_view.flags & SKI_TENSOR_VIEW_FLAG_CONTIGUOUS) != 0,
           "empty view metadata");

    tensor_storage_ptr complex_storage =
        tensor_new_storage(TENSOR_C64, {2}, &error);
    expect(complex_storage != nullptr, "complex storage create");
    ski_tensor_view complex_view{};
    expect(tensor_view_from_storage(*complex_storage, &complex_view, &error),
           "view complex storage");
    expect((complex_view.flags & SKI_TENSOR_VIEW_FLAG_COMPLEX) != 0,
           "complex view flag");

    tensor_error null_view_error;
    expect(!tensor_view_from_storage(*base, nullptr, &null_view_error),
           "null view output rejected");
    expect_kind(null_view_error, "tensor.invalid_value",
                "null view error kind");

    tensor_error bad_slice_error;
    expect(tensor_make_view(base, {2, 2}, {3, 1}, 41, &bad_slice_error) ==
               nullptr,
           "out-of-bounds slice rejected");
    expect_kind(bad_slice_error, "tensor.index", "bad slice error kind");
}

void test_readonly_buffer_view() {
    unsigned char *raw = new unsigned char[16]();
    std::shared_ptr<void> owner(raw, [](void *ptr) {
        delete[] static_cast<unsigned char *>(ptr);
    });
    tensor_error error;
    std::shared_ptr<tensor_buffer> buffer = tensor_buffer::wrap_host(
        16, tensor_device_id{}, owner, raw, true, &error);
    expect(buffer != nullptr && !error.failed(), "readonly buffer wrap");
    tensor_storage_ptr storage = std::make_shared<tensor_storage>(
        TENSOR_F64, std::vector<std::size_t>{2},
        std::vector<std::size_t>{1}, 0, 16, buffer, tensor_device_id{});
    ski_tensor_view view{};
    expect(tensor_view_from_storage(*storage, &view, &error),
           "view readonly storage");
    expect((view.flags & SKI_TENSOR_VIEW_FLAG_READONLY) != 0 &&
               (view.flags & SKI_TENSOR_VIEW_FLAG_HOST_ACCESSIBLE) != 0,
           "readonly view flags");
    expect(view.data == raw && storage->host_bytes() == raw,
           "readonly view data");
    expect(!storage->host_writable(), "readonly storage is not writable");
}

void test_device_storage_boundaries() {
    tensor_device_id cuda;
    cuda.provider = "cuda";
    cuda.index = 0;
    void *fake_device =
        reinterpret_cast<void *>(static_cast<std::uintptr_t>(0x2000));
    std::shared_ptr<void> owner(new int(0), [](void *ptr) {
        delete static_cast<int *>(ptr);
    });
    tensor_error error;
    std::shared_ptr<tensor_buffer> device_buffer =
        tensor_buffer::wrap_device(24, cuda, owner, fake_device, false,
                                   &error);
    expect(device_buffer != nullptr && !error.failed(),
           "device storage buffer wrap");
    tensor_storage_ptr storage = std::make_shared<tensor_storage>(
        TENSOR_F64, std::vector<std::size_t>{3},
        std::vector<std::size_t>{1}, 0, 24, device_buffer, cuda);
    expect(!storage->host_accessible() && storage->host_bytes() == nullptr,
           "device storage exposes no host bytes");
    expect(tensor_read_double(*storage, 0) == 0.0,
           "device storage read does not silently synchronize");
    double real = 0.0;
    double imag = 0.0;
    expect(!tensor_read_pair(*storage, 0, &real, &imag),
           "device storage pair read does not silently synchronize");

    tensor_error write_error;
    expect(!tensor_write_double(*storage, 0, 1.0, &write_error),
           "device storage host write rejected");
    expect_kind(write_error, "tensor.device_unavailable",
                "device write error kind");
    write_error = {};
    expect(!tensor_write_pair(*storage, 0, 1.0, 0.0, &write_error),
           "device storage pair write rejected");
    expect_kind(write_error, "tensor.device_unavailable",
                "device pair write error kind");

    tensor_error copy_error;
    expect(tensor_contiguous_copy(storage, &copy_error) == nullptr,
           "device contiguous copy is not silently host-allocated");
    expect_kind(copy_error, "tensor.device_unavailable",
                "device copy error kind");
    tensor_error astype_error;
    expect(tensor_astype_copy(storage, TENSOR_F32, &astype_error) == nullptr,
           "device astype copy is not silently host-allocated");
    expect_kind(astype_error, "tensor.device_unavailable",
                "device astype error kind");

    std::string bytes;
    tensor_error to_bytes_error;
    expect(!tensor_to_bytes(storage, &bytes, &to_bytes_error),
           "device to_bytes rejected without sync");
    expect_kind(to_bytes_error, "tensor.device_unavailable",
                "device to_bytes error kind");
    tensor_error raw_error;
    expect(!tensor_to_raw_bytes(storage, &bytes, &raw_error),
           "device to_raw_bytes rejected without sync");
    expect_kind(raw_error, "tensor.device_unavailable",
                "device to_raw_bytes error kind");

    expect(!tensor_equal(*storage, *storage),
           "device equality does not silently read host memory");
    expect(!tensor_all_close(*storage, *storage, 0.0, 0.0),
           "device all_close does not silently read host memory");

    ski_tensor_view view{};
    tensor_error view_error;
    expect(tensor_view_from_storage(*storage, &view, &view_error),
           "device view metadata is available");
    expect(view.abi_version == SKI_TENSOR_VIEW_ABI_VERSION &&
               view.dtype == static_cast<std::uint32_t>(TENSOR_F64) &&
               view.rank == 1 && view.shape[0] == 3 &&
               view.offset == 0 && view.nbytes == 24,
           "device view metadata fields");
    expect(view.provider != nullptr &&
               std::strcmp(view.provider, "cuda") == 0 &&
               view.device_index == 0,
           "device view provider and index");
    expect((view.flags & SKI_TENSOR_VIEW_FLAG_HOST_ACCESSIBLE) == 0 &&
               (view.flags & SKI_TENSOR_VIEW_FLAG_READONLY) == 0,
           "device view flags");
    expect(view.data == fake_device && view.buffer_handle == device_buffer.get(),
           "device view opaque data and buffer handle");

    tensor_error slice_error;
    tensor_storage_ptr slice = tensor_make_view(
        storage, {2}, {1}, 8, &slice_error);
    expect(slice != nullptr && !slice_error.failed(),
           "device slice view metadata");
    expect(slice->buffer == device_buffer &&
               slice->device.provider == "cuda" &&
               slice->device.index == 0 && !slice->host_accessible() &&
               slice->offset == 8,
           "device slice preserves buffer and device");
    ski_tensor_view slice_view{};
    tensor_error slice_view_error;
    expect(tensor_view_from_storage(*slice, &slice_view, &slice_view_error),
           "view device slice");
    expect(slice_view.offset == 8 && slice_view.shape[0] == 2 &&
               slice_view.provider != nullptr &&
               std::strcmp(slice_view.provider, "cuda") == 0 &&
               slice_view.data == fake_device,
           "device slice view fields");

    tensor_storage_ptr transposed = tensor_transpose_view(storage, &slice_error);
    expect(transposed != nullptr && transposed->buffer == device_buffer &&
               transposed->device.provider == "cuda" &&
               transposed->shape.size() == 1 && transposed->shape[0] == 3 &&
               !transposed->host_accessible(),
           "rank-1 device transpose preserves buffer and device");
    ski_tensor_view transpose_view{};
    expect(tensor_view_from_storage(*transposed, &transpose_view, &slice_error),
           "view device transpose");
    expect(transpose_view.provider != nullptr &&
               std::strcmp(transpose_view.provider, "cuda") == 0 &&
               transpose_view.data == fake_device &&
               (transpose_view.flags &
                SKI_TENSOR_VIEW_FLAG_HOST_ACCESSIBLE) == 0,
           "device transpose view metadata");
}

} // namespace

int main() {
    test_c_cpp_layout_agreement();
    test_buffer_kinds();
    test_cpu_storage_and_views();
    test_readonly_buffer_view();
    test_device_storage_boundaries();
    if (failures != 0) {
        std::fprintf(stderr, "%d tensor view ABI check(s) failed\n", failures);
        return 1;
    }
    std::printf("tensor view ABI tests passed\n");
    return 0;
}
