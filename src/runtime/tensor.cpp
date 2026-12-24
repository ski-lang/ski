#include "tensor.h"
#include "tensor_simd.h"

#include <cmath>
#include <cstring>
#include <limits>
#include <utility>

namespace {

bool mul_overflow(std::size_t a, std::size_t b, std::size_t *out) {
    if (a != 0 && b > std::numeric_limits<std::size_t>::max() / a)
        return true;
    if (out)
        *out = a * b;
    return false;
}

bool add_overflow(std::size_t a, std::size_t b, std::size_t *out) {
    if (a > std::numeric_limits<std::size_t>::max() - b)
        return true;
    if (out)
        *out = a + b;
    return false;
}

void fail(tensor_error *error, const char *kind, const std::string &message) {
    if (error)
        error->set(kind, message);
}

bool is_integer_dtype(tensor_dtype dtype) {
    return dtype == TENSOR_I8 || dtype == TENSOR_I16 ||
           dtype == TENSOR_I32 || dtype == TENSOR_I64 ||
           dtype == TENSOR_U8 || dtype == TENSOR_U16 ||
           dtype == TENSOR_U32;
}

} // namespace

const char *tensor_dtype_name(tensor_dtype dtype) {
    switch (dtype) {
        case TENSOR_F32: return "f32";
        case TENSOR_F64: return "f64";
        case TENSOR_I32: return "i32";
        case TENSOR_I64: return "i64";
        case TENSOR_C64: return "complex64";
        case TENSOR_C128: return "complex128";
        case TENSOR_I8: return "i8";
        case TENSOR_I16: return "i16";
        case TENSOR_F16: return "f16";
        case TENSOR_BF16: return "bf16";
        case TENSOR_U8: return "u8";
        case TENSOR_U16: return "u16";
        case TENSOR_U32: return "u32";
    }
    return "unknown";
}

bool tensor_dtype_is_complex(tensor_dtype dtype) {
    return dtype == TENSOR_C64 || dtype == TENSOR_C128;
}

bool tensor_dtype_parse(const char *name, tensor_dtype *out) {
    if (!name)
        return false;
    if (std::strcmp(name, "f32") == 0) {
        if (out) *out = TENSOR_F32;
        return true;
    }
    if (std::strcmp(name, "f64") == 0) {
        if (out) *out = TENSOR_F64;
        return true;
    }
    if (std::strcmp(name, "i32") == 0) {
        if (out) *out = TENSOR_I32;
        return true;
    }
    if (std::strcmp(name, "i64") == 0) {
        if (out) *out = TENSOR_I64;
        return true;
    }
    if (std::strcmp(name, "complex64") == 0 || std::strcmp(name, "c64") == 0) {
        if (out) *out = TENSOR_C64;
        return true;
    }
    if (std::strcmp(name, "complex128") == 0 ||
        std::strcmp(name, "c128") == 0) {
        if (out) *out = TENSOR_C128;
        return true;
    }
    if (std::strcmp(name, "i8") == 0 || std::strcmp(name, "int8") == 0) {
        if (out) *out = TENSOR_I8;
        return true;
    }
    if (std::strcmp(name, "i16") == 0 || std::strcmp(name, "int16") == 0) {
        if (out) *out = TENSOR_I16;
        return true;
    }
    if (std::strcmp(name, "f16") == 0 || std::strcmp(name, "float16") == 0 ||
        std::strcmp(name, "half") == 0) {
        if (out) *out = TENSOR_F16;
        return true;
    }
    if (std::strcmp(name, "bf16") == 0 || std::strcmp(name, "bfloat16") == 0) {
        if (out) *out = TENSOR_BF16;
        return true;
    }
    if (std::strcmp(name, "u8") == 0 || std::strcmp(name, "uint8") == 0) {
        if (out) *out = TENSOR_U8;
        return true;
    }
    if (std::strcmp(name, "u16") == 0 || std::strcmp(name, "uint16") == 0) {
        if (out) *out = TENSOR_U16;
        return true;
    }
    if (std::strcmp(name, "u32") == 0 || std::strcmp(name, "uint32") == 0) {
        if (out) *out = TENSOR_U32;
        return true;
    }
    return false;
}

std::size_t tensor_dtype_size(tensor_dtype dtype) {
    switch (dtype) {
        case TENSOR_F32:
        case TENSOR_I32:
            return 4;
        case TENSOR_F64:
        case TENSOR_I64:
            return 8;
        case TENSOR_C64:
            return 8;
        case TENSOR_C128:
            return 16;
        case TENSOR_I8:
            return 1;
        case TENSOR_U8:
            return 1;
        case TENSOR_U16:
            return 2;
        case TENSOR_U32:
            return 4;
        case TENSOR_I16:
        case TENSOR_F16:
        case TENSOR_BF16:
            return 2;
    }
    return 0;
}

bool tensor_numel(const std::vector<std::size_t> &shape, std::size_t *out,
                  tensor_error *error) {
    if (shape.size() > kMaxTensorRank) {
        fail(error, "tensor.rank",
             "tensor rank exceeds " + std::to_string(kMaxTensorRank));
        return false;
    }
    std::size_t count = 1;
    for (std::size_t dim : shape) {
        if (mul_overflow(count, dim, &count)) {
            fail(error, "tensor.shape", "shape product overflows address space");
            return false;
        }
    }
    if (out)
        *out = count;
    return true;
}

bool tensor_strides(const std::vector<std::size_t> &shape, tensor_dtype dtype,
                    std::vector<std::size_t> *out, tensor_error *error) {
    std::size_t count = 0;
    if (!tensor_numel(shape, &count, error))
        return false;
    const std::size_t itemsize = tensor_dtype_size(dtype);
    if (itemsize == 0) {
        fail(error, "tensor.unsupported_dtype", "unsupported tensor dtype");
        return false;
    }
    if (mul_overflow(count, itemsize, nullptr)) {
        fail(error, "tensor.shape", "tensor byte size overflows address space");
        return false;
    }

    std::vector<std::size_t> result(shape.size(), 1);
    std::size_t stride = 1;
    for (std::size_t i = shape.size(); i-- > 0;) {
        result[i] = stride;
        if (i > 0) {
            if (shape[i] == 0) {
                stride = 0;
            } else if (mul_overflow(stride, shape[i], &stride)) {
                fail(error, "tensor.shape",
                     "tensor stride overflows address space");
                return false;
            }
        }
    }
    if (out)
        *out = std::move(result);
    return true;
}

std::string tensor_device_name(const tensor_device_id &device) {
    if (tensor_device_is_cpu(device))
        return "cpu";
    if (device.index < 0)
        return device.provider;
    return device.provider + ":" + std::to_string(device.index);
}

bool tensor_buffer::host_accessible() const {
    return tensor_device_is_cpu(device) &&
           (host_memory != nullptr || nbytes == 0);
}

const unsigned char *tensor_buffer::host_data() const {
    return host_accessible() ? host_memory : nullptr;
}

unsigned char *tensor_buffer::host_data() {
    return host_accessible() ? host_memory : nullptr;
}

void *tensor_buffer::opaque_data() const {
    return host_accessible() ? const_cast<unsigned char *>(host_data())
                             : device_memory;
}

std::shared_ptr<tensor_buffer> tensor_buffer::allocate(
    std::size_t nbytes, const tensor_device_id &device,
    tensor_error *error) {
    if (!tensor_device_is_cpu(device)) {
        if (error) {
            error->set("tensor.device_unavailable",
                       "device buffer allocation is not available in this "
                       "build");
        }
        return nullptr;
    }
    auto buffer = std::make_shared<tensor_buffer>();
    buffer->nbytes = nbytes;
    buffer->device = device;
    const std::size_t words = nbytes / 8 + (nbytes % 8 != 0 ? 1 : 0);
    auto storage = std::make_shared<std::vector<std::uint64_t>>(words, 0);
    buffer->host_memory =
        reinterpret_cast<unsigned char *>(storage->data());
    buffer->owner = storage;
    return buffer;
}

std::shared_ptr<tensor_buffer> tensor_buffer::wrap_host(
    std::size_t nbytes, const tensor_device_id &device,
    std::shared_ptr<void> owner, unsigned char *host_memory, bool readonly,
    tensor_error *error) {
    if (!owner) {
        fail(error, "tensor.invalid_value",
             "tensor buffer owner must not be empty");
        return nullptr;
    }
    if (nbytes > 0 && !host_memory) {
        fail(error, "tensor.invalid_value",
             "host tensor buffer pointer must not be null");
        return nullptr;
    }
    if (!tensor_device_is_cpu(device)) {
        fail(error, "tensor.invalid_device",
             "wrap_host requires the cpu device");
        return nullptr;
    }
    auto buffer = std::make_shared<tensor_buffer>();
    buffer->nbytes = nbytes;
    buffer->device = device;
    buffer->readonly = readonly;
    buffer->owner = std::move(owner);
    buffer->host_memory = host_memory;
    return buffer;
}

std::shared_ptr<tensor_buffer> tensor_buffer::wrap_device(
    std::size_t nbytes, const tensor_device_id &device,
    std::shared_ptr<void> owner, void *device_memory, bool readonly,
    tensor_error *error) {
    if (!owner) {
        fail(error, "tensor.invalid_value",
             "tensor buffer owner must not be empty");
        return nullptr;
    }
    if (tensor_device_is_cpu(device)) {
        fail(error, "tensor.invalid_device",
             "wrap_device requires a non-cpu device");
        return nullptr;
    }
    if (nbytes > 0 && !device_memory) {
        fail(error, "tensor.invalid_value",
             "device tensor buffer pointer must not be null");
        return nullptr;
    }
    auto buffer = std::make_shared<tensor_buffer>();
    buffer->nbytes = nbytes;
    buffer->device = device;
    buffer->readonly = readonly;
    buffer->owner = std::move(owner);
    buffer->device_memory = device_memory;
    return buffer;
}

tensor_storage::tensor_storage(tensor_dtype dtype_,
                               std::vector<std::size_t> shape_)
    : dtype(dtype_), shape(std::move(shape_)), offset(0), nbytes(0) {
    tensor_error error;
    if (!tensor_strides(shape, dtype, &strides, &error)) {
        strides.assign(shape.size(), 0);
        return;
    }
    std::size_t count = 0;
    if (!tensor_numel(shape, &count, nullptr))
        return;
    if (mul_overflow(count, itemsize(), &nbytes))
        return;
    buffer = tensor_buffer::allocate(nbytes, tensor_device_id{}, nullptr);
    device = tensor_device_id{};
}

tensor_storage::tensor_storage(tensor_dtype dtype_,
                               std::vector<std::size_t> shape_,
                               std::vector<std::size_t> strides_,
                               std::size_t offset_, std::size_t nbytes_,
                               std::shared_ptr<tensor_buffer> buffer_,
                               const tensor_device_id &device_)
    : dtype(dtype_), shape(std::move(shape_)), strides(std::move(strides_)),
      offset(offset_), nbytes(nbytes_), buffer(std::move(buffer_)),
      device(device_) {}

std::size_t tensor_storage::count() const {
    std::size_t result = 0;
    if (!tensor_numel(shape, &result, nullptr))
        return 0;
    return result;
}

bool tensor_storage::is_contiguous() const {
    if (rank() == 0)
        return true;
    std::vector<std::size_t> dense;
    tensor_error error;
    if (!tensor_strides(shape, dtype, &dense, &error))
        return false;
    return strides == dense;
}

const unsigned char *tensor_storage::host_bytes() const {
    return buffer ? buffer->host_data() : nullptr;
}

unsigned char *tensor_storage::host_bytes() {
    return buffer ? buffer->host_data() : nullptr;
}

bool tensor_storage::flat_byte_offset(std::size_t flat,
                                      std::size_t *out) const {
    if (flat >= count())
        return false;
    std::size_t byte_offset = offset;
    for (std::size_t i = shape.size(); i-- > 0;) {
        const std::size_t index = flat % shape[i];
        flat /= shape[i];
        std::size_t delta = 0;
        if (index != 0 &&
            (mul_overflow(index, strides[i], &delta) ||
             mul_overflow(delta, itemsize(), &delta) ||
             add_overflow(byte_offset, delta, &byte_offset)))
            return false;
    }
    if (out)
        *out = byte_offset;
    return true;
}

tensor_storage_ptr tensor_new_storage(
    tensor_dtype dtype, const std::vector<std::size_t> &shape,
    tensor_error *error, const tensor_device_id &device) {
    if (!tensor_strides(shape, dtype, nullptr, error))
        return nullptr;
    if (!tensor_device_is_cpu(device)) {
        fail(error, "tensor.device_unavailable",
             "device buffer allocation is not available in this build");
        return nullptr;
    }
    auto storage = std::make_shared<tensor_storage>(dtype, shape);
    storage->device = device;
    return storage;
}

tensor_storage_ptr tensor_make_view(
    const tensor_storage_ptr &base, std::vector<std::size_t> shape,
    std::vector<std::size_t> strides, std::size_t offset,
    tensor_error *error) {
    if (!base) {
        fail(error, "tensor.shape", "cannot make a view of an empty tensor");
        return nullptr;
    }
    if (shape.size() > kMaxTensorRank || strides.size() != shape.size()) {
        fail(error, "tensor.rank", "invalid view rank or stride length");
        return nullptr;
    }
    std::size_t count = 0;
    if (!tensor_numel(shape, &count, error))
        return nullptr;

    const std::size_t itemsize = tensor_dtype_size(base->dtype);
    std::size_t span = 0;
    for (std::size_t i = 0; i < shape.size(); ++i) {
        if (shape[i] == 0)
            continue;
        std::size_t delta = 0;
        if (mul_overflow(shape[i] - 1, strides[i], &delta) ||
            mul_overflow(delta, itemsize, &delta)) {
            fail(error, "tensor.shape", "view stride overflows address space");
            return nullptr;
        }
        if (add_overflow(span, delta, &span)) {
            fail(error, "tensor.shape", "view span overflows address space");
            return nullptr;
        }
    }
    std::size_t end = 0;
    if (add_overflow(offset, span, &end) ||
        (count != 0 && add_overflow(end, itemsize, &end)) ||
        end > base->nbytes) {
        fail(error, "tensor.index", "view extends beyond tensor storage");
        return nullptr;
    }

    return std::make_shared<tensor_storage>(
        base->dtype, std::move(shape), std::move(strides), offset, base->nbytes,
        base->buffer, base->device);
}

tensor_storage_ptr tensor_contiguous_copy(const tensor_storage_ptr &src,
                                          tensor_error *error) {
    if (!src) {
        fail(error, "tensor.shape", "cannot copy an empty tensor");
        return nullptr;
    }
    tensor_storage_ptr dst =
        tensor_new_storage(src->dtype, src->shape, error, src->device);
    if (!dst)
        return nullptr;
    const std::size_t itemsize = src->itemsize();
    const std::size_t count = src->count();
    for (std::size_t i = 0; i < count; ++i) {
        std::size_t from = 0;
        if (!src->flat_byte_offset(i, &from)) {
            fail(error, "tensor.index", "invalid tensor index during copy");
            return nullptr;
        }
        std::memcpy(dst->host_bytes() + i * itemsize, src->host_bytes() + from,
                    itemsize);
    }
    return dst;
}

tensor_storage_ptr tensor_astype_copy(const tensor_storage_ptr &src,
                                      tensor_dtype dtype,
                                      tensor_error *error) {
    if (!src) {
        fail(error, "tensor.shape", "cannot convert an empty tensor");
        return nullptr;
    }
    tensor_storage_ptr dst =
        tensor_new_storage(dtype, src->shape, error, src->device);
    if (!dst)
        return nullptr;
    const bool source_is_int =
        src->dtype == TENSOR_I8 || src->dtype == TENSOR_I16 ||
        src->dtype == TENSOR_I32 || src->dtype == TENSOR_I64 ||
        src->dtype == TENSOR_U8 || src->dtype == TENSOR_U16 ||
        src->dtype == TENSOR_U32;
    const bool target_is_int =
        dst->dtype == TENSOR_I8 || dst->dtype == TENSOR_I16 ||
        dst->dtype == TENSOR_I32 || dst->dtype == TENSOR_I64 ||
        dst->dtype == TENSOR_U8 || dst->dtype == TENSOR_U16 ||
        dst->dtype == TENSOR_U32;
    const bool source_is_complex = tensor_dtype_is_complex(src->dtype);
    const bool target_is_complex = tensor_dtype_is_complex(dst->dtype);
    if (source_is_complex && !target_is_complex) {
        fail(error, "tensor.unsupported_dtype",
             "complex astype to a real dtype is not supported; use real() or imag()");
        return nullptr;
    }
    const std::size_t count = src->count();
    if (source_is_complex || target_is_complex) {
        for (std::size_t i = 0; i < count; ++i) {
            double re = 0.0;
            double im = 0.0;
            if (!tensor_read_pair(*src, i, &re, &im)) {
                fail(error, "tensor.index",
                     "invalid tensor index during astype");
                return nullptr;
            }
            if (!tensor_write_pair(*dst, i, re, im, error))
                return nullptr;
        }
        return dst;
    }
    for (std::size_t i = 0; i < count; ++i) {
        if (source_is_int) {
            std::size_t from = 0;
            if (!src->flat_byte_offset(i, &from)) {
                fail(error, "tensor.index",
                     "invalid tensor index during astype");
                return nullptr;
            }
            std::int64_t value = 0;
            if (src->dtype == TENSOR_I8) {
                std::int8_t narrow = 0;
                std::memcpy(&narrow, src->host_bytes() + from, sizeof(narrow));
                value = narrow;
            } else if (src->dtype == TENSOR_U8) {
                std::uint8_t narrow = 0;
                std::memcpy(&narrow, src->host_bytes() + from, sizeof(narrow));
                value = narrow;
            } else if (src->dtype == TENSOR_U16) {
                std::uint16_t narrow = 0;
                std::memcpy(&narrow, src->host_bytes() + from, sizeof(narrow));
                value = narrow;
            } else if (src->dtype == TENSOR_U32) {
                std::uint32_t narrow = 0;
                std::memcpy(&narrow, src->host_bytes() + from, sizeof(narrow));
                value = narrow;
            } else if (src->dtype == TENSOR_I16) {
                std::int16_t narrow = 0;
                std::memcpy(&narrow, src->host_bytes() + from, sizeof(narrow));
                value = narrow;
            } else if (src->dtype == TENSOR_I32) {
                std::int32_t narrow = 0;
                std::memcpy(&narrow, src->host_bytes() + from, sizeof(narrow));
                value = narrow;
            } else {
                std::memcpy(&value, src->host_bytes() + from, sizeof(value));
            }
            bool ok = target_is_int
                          ? tensor_write_int64(*dst, i, value, error)
                          : tensor_write_double(*dst, i, (double)value, error);
            if (!ok)
                return nullptr;
        } else {
            if (!tensor_write_double(*dst, i, tensor_read_double(*src, i),
                                     error))
                return nullptr;
        }
    }
    return dst;
}

tensor_storage_ptr tensor_slice_view(const tensor_storage_ptr &base,
                                     std::size_t dim, std::size_t start,
                                     std::size_t stop, tensor_error *error) {
    if (!base) {
        fail(error, "tensor.shape", "cannot slice an empty tensor");
        return nullptr;
    }
    if (dim >= base->rank()) {
        fail(error, "tensor.index", "slice dimension out of range");
        return nullptr;
    }
    if (start > stop || stop > base->shape[dim]) {
        fail(error, "tensor.index", "slice range is out of bounds");
        return nullptr;
    }
    std::vector<std::size_t> shape = base->shape;
    shape[dim] = stop - start;
    std::size_t offset = base->offset;
    if (start != 0) {
        std::size_t delta = 0;
        if (mul_overflow(start, base->strides[dim], &delta) ||
            mul_overflow(delta, base->itemsize(), &delta) ||
            add_overflow(offset, delta, &offset)) {
            fail(error, "tensor.shape", "slice offset overflows address space");
            return nullptr;
        }
    }
    return tensor_make_view(base, std::move(shape), base->strides, offset,
                            error);
}

tensor_storage_ptr tensor_slice_step_view(const tensor_storage_ptr &base,
                                          std::size_t dim, std::size_t start,
                                          std::size_t stop, std::size_t step,
                                          tensor_error *error) {
    if (!base) {
        fail(error, "tensor.shape", "cannot slice an empty tensor");
        return nullptr;
    }
    if (dim >= base->rank()) {
        fail(error, "tensor.index", "slice dimension out of range");
        return nullptr;
    }
    if (step == 0) {
        fail(error, "tensor.invalid_value", "slice step cannot be zero");
        return nullptr;
    }
    if (start > stop || stop > base->shape[dim]) {
        fail(error, "tensor.index", "slice range is out of bounds");
        return nullptr;
    }
    std::vector<std::size_t> shape = base->shape;
    shape[dim] = (stop - start + step - 1) / step;
    std::vector<std::size_t> strides = base->strides;
    if (mul_overflow(strides[dim], step, &strides[dim])) {
        fail(error, "tensor.shape", "slice stride overflows address space");
        return nullptr;
    }
    std::size_t offset = base->offset;
    if (start != 0) {
        std::size_t delta = 0;
        if (mul_overflow(start, base->strides[dim], &delta) ||
            mul_overflow(delta, base->itemsize(), &delta) ||
            add_overflow(offset, delta, &offset)) {
            fail(error, "tensor.shape", "slice offset overflows address space");
            return nullptr;
        }
    }
    return tensor_make_view(base, std::move(shape), std::move(strides),
                            offset, error);
}

tensor_storage_ptr tensor_slice_reverse_copy(
    const tensor_storage_ptr &base, std::size_t dim, std::size_t start,
    std::size_t stop, std::size_t step, tensor_error *error) {
    if (!base) {
        fail(error, "tensor.shape", "cannot slice an empty tensor");
        return nullptr;
    }
    if (dim >= base->rank()) {
        fail(error, "tensor.index", "slice dimension out of range");
        return nullptr;
    }
    if (step == 0) {
        fail(error, "tensor.invalid_value", "slice step cannot be zero");
        return nullptr;
    }
    if (start > stop || stop > base->shape[dim]) {
        fail(error, "tensor.index", "slice range is out of bounds");
        return nullptr;
    }
    const std::size_t count =
        stop > start ? (stop - start + step - 1) / step : 0;
    std::vector<std::size_t> shape = base->shape;
    shape[dim] = count;
    tensor_storage_ptr dst =
        tensor_new_storage(base->dtype, shape, error, base->device);
    if (!dst)
        return nullptr;
    const std::size_t itemsize = base->itemsize();
    std::vector<std::size_t> coordinate(shape.size(), 0);
    const std::size_t total = dst->count();
    for (std::size_t flat = 0; flat < total; ++flat) {
        std::size_t source_flat = 0;
        for (std::size_t d = 0; d < shape.size(); ++d) {
            const std::size_t index =
                d == dim ? stop - 1 - coordinate[d] * step : coordinate[d];
            source_flat = source_flat * base->shape[d] + index;
        }
        std::size_t source_byte = 0;
        if (!base->flat_byte_offset(source_flat, &source_byte)) {
            fail(error, "tensor.index", "invalid tensor element index");
            return nullptr;
        }
        std::memcpy(dst->host_bytes() + flat * itemsize,
                    base->host_bytes() + source_byte, itemsize);
        for (std::size_t d = shape.size(); d-- > 0;) {
            if (++coordinate[d] < shape[d])
                break;
            coordinate[d] = 0;
        }
    }
    return dst;
}

tensor_storage_ptr tensor_transpose_view(const tensor_storage_ptr &base,
                                         tensor_error *error) {
    if (!base) {
        fail(error, "tensor.shape", "cannot transpose an empty tensor");
        return nullptr;
    }
    std::vector<std::size_t> shape = base->shape;
    std::vector<std::size_t> strides = base->strides;
    for (std::size_t left = 0, right = shape.empty() ? 0 : shape.size() - 1;
         left < right; ++left, --right) {
        std::swap(shape[left], shape[right]);
        std::swap(strides[left], strides[right]);
    }
    return tensor_make_view(base, std::move(shape), std::move(strides),
                            base->offset, error);
}

tensor_storage_ptr tensor_reshape_view(
    const tensor_storage_ptr &base, const std::vector<std::size_t> &shape,
    tensor_error *error) {
    if (!base) {
        fail(error, "tensor.shape", "cannot reshape an empty tensor");
        return nullptr;
    }
    std::size_t count = 0;
    if (!tensor_numel(shape, &count, error))
        return nullptr;
    if (count != base->count()) {
        fail(error, "tensor.shape_mismatch",
             "reshape must preserve the number of elements");
        return nullptr;
    }
    if (base->shape == shape)
        return tensor_make_view(base, shape, base->strides, base->offset,
                                error);
    if (base->is_contiguous()) {
        std::vector<std::size_t> strides;
        if (!tensor_strides(shape, base->dtype, &strides, error))
            return nullptr;
        return tensor_make_view(base, shape, std::move(strides), base->offset,
                                error);
    }
    /* A non-contiguous reshape is allowed only when it removes size-1 axes.
     * This preserves the element mapping and is what Matrix.col needs. */
    std::vector<std::size_t> squeezed_shape;
    std::vector<std::size_t> squeezed_strides;
    for (std::size_t i = 0; i < base->shape.size(); ++i) {
        if (base->shape[i] == 1)
            continue;
        squeezed_shape.push_back(base->shape[i]);
        squeezed_strides.push_back(base->strides[i]);
    }
    if (squeezed_shape != shape) {
        fail(error, "tensor.not_contiguous",
             "reshape requires a contiguous tensor or singleton-axis removal");
        return nullptr;
    }
    return tensor_make_view(base, shape, std::move(squeezed_strides),
                            base->offset, error);
}

double tensor_read_double(const tensor_storage &storage, std::size_t flat) {
    if (!storage.host_accessible())
        return 0.0;
    std::size_t byte_offset = 0;
    if (!storage.flat_byte_offset(flat, &byte_offset))
        return 0.0;
    const unsigned char *p = storage.host_bytes() + byte_offset;
    switch (storage.dtype) {
        case TENSOR_F32: {
            float value = 0.0f;
            std::memcpy(&value, p, sizeof(value));
            return static_cast<double>(value);
        }
        case TENSOR_F64: {
            double value = 0.0;
            std::memcpy(&value, p, sizeof(value));
            return value;
        }
        case TENSOR_I8: {
            std::int8_t value = 0;
            std::memcpy(&value, p, sizeof(value));
            return static_cast<double>(value);
        }
        case TENSOR_U8: {
            std::uint8_t value = 0;
            std::memcpy(&value, p, sizeof(value));
            return static_cast<double>(value);
        }
        case TENSOR_U16: {
            std::uint16_t value = 0;
            std::memcpy(&value, p, sizeof(value));
            return static_cast<double>(value);
        }
        case TENSOR_U32: {
            std::uint32_t value = 0;
            std::memcpy(&value, p, sizeof(value));
            return static_cast<double>(value);
        }
        case TENSOR_I16: {
            std::int16_t value = 0;
            std::memcpy(&value, p, sizeof(value));
            return static_cast<double>(value);
        }
        case TENSOR_F16: {
            std::uint16_t value = 0;
            std::memcpy(&value, p, sizeof(value));
            return static_cast<double>(tensor_half_to_float(value));
        }
        case TENSOR_BF16: {
            std::uint16_t value = 0;
            std::memcpy(&value, p, sizeof(value));
            return static_cast<double>(tensor_bf16_to_float(value));
        }
        case TENSOR_I32: {
            std::int32_t value = 0;
            std::memcpy(&value, p, sizeof(value));
            return static_cast<double>(value);
        }
        case TENSOR_I64: {
            std::int64_t value = 0;
            std::memcpy(&value, p, sizeof(value));
            return static_cast<double>(value);
        }
        case TENSOR_C64: {
            float value = 0.0f;
            std::memcpy(&value, p, sizeof(value));
            return static_cast<double>(value);
        }
        case TENSOR_C128: {
            double value = 0.0;
            std::memcpy(&value, p, sizeof(value));
            return value;
        }
    }
    return 0.0;
}

bool tensor_read_pair(const tensor_storage &storage, std::size_t flat,
                      double *real, double *imag) {
    if (!storage.host_accessible())
        return false;
    std::size_t byte_offset = 0;
    if (!storage.flat_byte_offset(flat, &byte_offset))
        return false;
    const unsigned char *p = storage.host_bytes() + byte_offset;
    switch (storage.dtype) {
        case TENSOR_C64: {
            float pair[2] = {0.0f, 0.0f};
            std::memcpy(pair, p, sizeof(pair));
            if (real) *real = static_cast<double>(pair[0]);
            if (imag) *imag = static_cast<double>(pair[1]);
            return true;
        }
        case TENSOR_C128: {
            double pair[2] = {0.0, 0.0};
            std::memcpy(pair, p, sizeof(pair));
            if (real) *real = pair[0];
            if (imag) *imag = pair[1];
            return true;
        }
        default:
            break;
    }
    if (real) *real = tensor_read_double(storage, flat);
    if (imag) *imag = 0.0;
    return true;
}

bool tensor_write_double(tensor_storage &storage, std::size_t flat,
                         double value, tensor_error *error) {
    if (!storage.host_accessible()) {
        fail(error, "tensor.device_unavailable",
             "tensor data is not host-accessible; transfer to cpu first");
        return false;
    }
    std::size_t byte_offset = 0;
    if (!storage.flat_byte_offset(flat, &byte_offset)) {
        fail(error, "tensor.index", "tensor index out of range");
        return false;
    }
    unsigned char *p = storage.host_bytes() + byte_offset;
    switch (storage.dtype) {
        case TENSOR_F32: {
            float converted = static_cast<float>(value);
            std::memcpy(p, &converted, sizeof(converted));
            return true;
        }
        case TENSOR_F64: {
            std::memcpy(p, &value, sizeof(value));
            return true;
        }
        case TENSOR_I8: {
            if (!std::isfinite(value) ||
                value < static_cast<double>(std::numeric_limits<std::int8_t>::min()) ||
                value > static_cast<double>(std::numeric_limits<std::int8_t>::max())) {
                fail(error, "tensor.overflow", "value does not fit i8");
                return false;
            }
            std::int8_t converted = static_cast<std::int8_t>(value);
            std::memcpy(p, &converted, sizeof(converted));
            return true;
        }
        case TENSOR_U8: {
            if (!std::isfinite(value) || value < 0.0 ||
                value > static_cast<double>(
                            std::numeric_limits<std::uint8_t>::max())) {
                fail(error, "tensor.overflow", "value does not fit u8");
                return false;
            }
            std::uint8_t converted = static_cast<std::uint8_t>(value);
            std::memcpy(p, &converted, sizeof(converted));
            return true;
        }
        case TENSOR_U16: {
            if (!std::isfinite(value) || value < 0.0 ||
                value > static_cast<double>(
                            std::numeric_limits<std::uint16_t>::max())) {
                fail(error, "tensor.overflow", "value does not fit u16");
                return false;
            }
            std::uint16_t converted = static_cast<std::uint16_t>(value);
            std::memcpy(p, &converted, sizeof(converted));
            return true;
        }
        case TENSOR_U32: {
            if (!std::isfinite(value) || value < 0.0 ||
                value > static_cast<double>(
                            std::numeric_limits<std::uint32_t>::max())) {
                fail(error, "tensor.overflow", "value does not fit u32");
                return false;
            }
            std::uint32_t converted = static_cast<std::uint32_t>(value);
            std::memcpy(p, &converted, sizeof(converted));
            return true;
        }
        case TENSOR_I16: {
            if (!std::isfinite(value) ||
                value < static_cast<double>(std::numeric_limits<std::int16_t>::min()) ||
                value > static_cast<double>(std::numeric_limits<std::int16_t>::max())) {
                fail(error, "tensor.overflow", "value does not fit i16");
                return false;
            }
            std::int16_t converted = static_cast<std::int16_t>(value);
            std::memcpy(p, &converted, sizeof(converted));
            return true;
        }
        case TENSOR_F16: {
            std::uint16_t converted =
                tensor_float_to_half(static_cast<float>(value));
            std::memcpy(p, &converted, sizeof(converted));
            return true;
        }
        case TENSOR_BF16: {
            std::uint16_t converted =
                tensor_float_to_bf16(static_cast<float>(value));
            std::memcpy(p, &converted, sizeof(converted));
            return true;
        }
        case TENSOR_I32: {
            if (!std::isfinite(value) ||
                value < static_cast<double>(std::numeric_limits<std::int32_t>::min()) ||
                value > static_cast<double>(std::numeric_limits<std::int32_t>::max())) {
                fail(error, "tensor.overflow", "value does not fit i32");
                return false;
            }
            std::int32_t converted = static_cast<std::int32_t>(value);
            std::memcpy(p, &converted, sizeof(converted));
            return true;
        }
        case TENSOR_I64: {
            const double limit = std::ldexp(1.0, 63);
            if (!std::isfinite(value) || value < -limit || value >= limit) {
                fail(error, "tensor.overflow", "value does not fit i64");
                return false;
            }
            std::int64_t converted = static_cast<std::int64_t>(value);
            std::memcpy(p, &converted, sizeof(converted));
            return true;
        }
        case TENSOR_C64: {
            float pair[2] = {static_cast<float>(value), 0.0f};
            std::memcpy(p, pair, sizeof(pair));
            return true;
        }
        case TENSOR_C128: {
            double pair[2] = {value, 0.0};
            std::memcpy(p, pair, sizeof(pair));
            return true;
        }
    }
    fail(error, "tensor.unsupported_dtype", "unsupported tensor dtype");
    return false;
}

bool tensor_write_pair(tensor_storage &storage, std::size_t flat, double real,
                       double imag, tensor_error *error) {
    if (!storage.host_accessible()) {
        fail(error, "tensor.device_unavailable",
             "tensor data is not host-accessible; transfer to cpu first");
        return false;
    }
    std::size_t byte_offset = 0;
    if (!storage.flat_byte_offset(flat, &byte_offset)) {
        fail(error, "tensor.index", "tensor index out of range");
        return false;
    }
    unsigned char *p = storage.host_bytes() + byte_offset;
    if (storage.dtype == TENSOR_C64) {
        float pair[2] = {static_cast<float>(real), static_cast<float>(imag)};
        std::memcpy(p, pair, sizeof(pair));
        return true;
    }
    if (storage.dtype == TENSOR_C128) {
        double pair[2] = {real, imag};
        std::memcpy(p, pair, sizeof(pair));
        return true;
    }
    if (imag != 0.0) {
        fail(error, "tensor.dtype_mismatch",
             "cannot write an imaginary component to a real tensor");
        return false;
    }
    if (storage.dtype == TENSOR_F32 || storage.dtype == TENSOR_F64)
        return tensor_write_double(storage, flat, real, error);
    if (storage.dtype == TENSOR_I8 || storage.dtype == TENSOR_I16 ||
        storage.dtype == TENSOR_I32 || storage.dtype == TENSOR_I64 ||
        storage.dtype == TENSOR_U8 || storage.dtype == TENSOR_U16 ||
        storage.dtype == TENSOR_U32)
        return tensor_write_int64(storage, flat,
                                  static_cast<std::int64_t>(real), error);
    fail(error, "tensor.unsupported_dtype", "unsupported tensor dtype");
    return false;
}

bool tensor_write_int64(tensor_storage &storage, std::size_t flat,
                        std::int64_t value, tensor_error *error) {
    if (!storage.host_accessible()) {
        fail(error, "tensor.device_unavailable",
             "tensor data is not host-accessible; transfer to cpu first");
        return false;
    }
    std::size_t byte_offset = 0;
    if (!storage.flat_byte_offset(flat, &byte_offset)) {
        fail(error, "tensor.index", "tensor index out of range");
        return false;
    }
    unsigned char *p = storage.host_bytes() + byte_offset;
    switch (storage.dtype) {
        case TENSOR_I8: {
            if (value < std::numeric_limits<std::int8_t>::min() ||
                value > std::numeric_limits<std::int8_t>::max()) {
                fail(error, "tensor.overflow", "value does not fit i8");
                return false;
            }
            std::int8_t converted = static_cast<std::int8_t>(value);
            std::memcpy(p, &converted, sizeof(converted));
            return true;
        }
        case TENSOR_U8: {
            if (value < 0 ||
                value > std::numeric_limits<std::uint8_t>::max()) {
                fail(error, "tensor.overflow", "value does not fit u8");
                return false;
            }
            std::uint8_t converted = static_cast<std::uint8_t>(value);
            std::memcpy(p, &converted, sizeof(converted));
            return true;
        }
        case TENSOR_U16: {
            if (!std::isfinite(value) || value < 0.0 ||
                value > static_cast<double>(
                            std::numeric_limits<std::uint16_t>::max())) {
                fail(error, "tensor.overflow", "value does not fit u16");
                return false;
            }
            std::uint16_t converted = static_cast<std::uint16_t>(value);
            std::memcpy(p, &converted, sizeof(converted));
            return true;
        }
        case TENSOR_U32: {
            if (!std::isfinite(value) || value < 0.0 ||
                value > static_cast<double>(
                            std::numeric_limits<std::uint32_t>::max())) {
                fail(error, "tensor.overflow", "value does not fit u32");
                return false;
            }
            std::uint32_t converted = static_cast<std::uint32_t>(value);
            std::memcpy(p, &converted, sizeof(converted));
            return true;
        }
        case TENSOR_I16: {
            if (value < std::numeric_limits<std::int16_t>::min() ||
                value > std::numeric_limits<std::int16_t>::max()) {
                fail(error, "tensor.overflow", "value does not fit i16");
                return false;
            }
            std::int16_t converted = static_cast<std::int16_t>(value);
            std::memcpy(p, &converted, sizeof(converted));
            return true;
        }
        case TENSOR_F16: {
            std::uint16_t converted = tensor_float_to_half(
                static_cast<float>(value));
            std::memcpy(p, &converted, sizeof(converted));
            return true;
        }
        case TENSOR_BF16: {
            std::uint16_t converted = tensor_float_to_bf16(
                static_cast<float>(value));
            std::memcpy(p, &converted, sizeof(converted));
            return true;
        }
        case TENSOR_I32: {
            if (value < std::numeric_limits<std::int32_t>::min() ||
                value > std::numeric_limits<std::int32_t>::max()) {
                fail(error, "tensor.overflow", "value does not fit i32");
                return false;
            }
            std::int32_t converted = static_cast<std::int32_t>(value);
            std::memcpy(p, &converted, sizeof(converted));
            return true;
        }
        case TENSOR_I64:
            std::memcpy(p, &value, sizeof(value));
            return true;
        case TENSOR_F32: {
            float converted = static_cast<float>(value);
            std::memcpy(p, &converted, sizeof(converted));
            return true;
        }
        case TENSOR_F64: {
            double converted = static_cast<double>(value);
            std::memcpy(p, &converted, sizeof(converted));
            return true;
        }
        case TENSOR_C64: {
            float pair[2] = {static_cast<float>(value), 0.0f};
            std::memcpy(p, pair, sizeof(pair));
            return true;
        }
        case TENSOR_C128: {
            double pair[2] = {static_cast<double>(value), 0.0};
            std::memcpy(p, pair, sizeof(pair));
            return true;
        }
    }
    fail(error, "tensor.unsupported_dtype", "unsupported tensor dtype");
    return false;
}

bool tensor_from_parts(const tensor_storage_ptr &real,
                       const tensor_storage_ptr &imag,
                       tensor_storage_ptr *out, tensor_error *error) {
    if (!real || !imag) {
        fail(error, "tensor.shape", "complex parts must not be empty");
        return false;
    }
    if (real->shape != imag->shape) {
        fail(error, "tensor.shape_mismatch",
             "complex real and imaginary parts must have the same shape");
        return false;
    }
    if (real->dtype != imag->dtype ||
        (real->dtype != TENSOR_F32 && real->dtype != TENSOR_F64)) {
        fail(error, "tensor.dtype_mismatch",
             "complex parts must both be f32 or both be f64");
        return false;
    }
    const tensor_dtype dtype =
        real->dtype == TENSOR_F32 ? TENSOR_C64 : TENSOR_C128;
    tensor_storage_ptr dst =
        tensor_new_storage(dtype, real->shape, error, real->device);
    if (!dst)
        return false;
    const std::size_t count = real->count();
    if (real->is_contiguous() && imag->is_contiguous()) {
        if (dtype == TENSOR_C64) {
            const float *rp = reinterpret_cast<const float *>(
                real->host_bytes() + real->offset);
            const float *ip = reinterpret_cast<const float *>(
                imag->host_bytes() + imag->offset);
            float *target = reinterpret_cast<float *>(dst->host_bytes());
            tensor_simd_from_parts_c64(rp, ip, target, count);
        } else {
            const double *rp = reinterpret_cast<const double *>(
                real->host_bytes() + real->offset);
            const double *ip = reinterpret_cast<const double *>(
                imag->host_bytes() + imag->offset);
            double *target = reinterpret_cast<double *>(dst->host_bytes());
            tensor_simd_from_parts_c128(rp, ip, target, count);
        }
        *out = std::move(dst);
        return true;
    }
    for (std::size_t i = 0; i < count; ++i) {
        double re = 0.0;
        double im = 0.0;
        if (!tensor_read_pair(*real, i, &re, &im)) {
            fail(error, "tensor.index", "invalid real component index");
            return false;
        }
        if (!tensor_read_pair(*imag, i, &im, nullptr)) {
            fail(error, "tensor.index", "invalid imaginary component index");
            return false;
        }
        if (!tensor_write_pair(*dst, i, re, im, error))
            return false;
    }
    *out = std::move(dst);
    return true;
}

bool tensor_real_part(const tensor_storage_ptr &src, tensor_storage_ptr *out,
                      tensor_error *error) {
    if (!src) {
        fail(error, "tensor.shape", "cannot read an empty tensor");
        return false;
    }
    tensor_dtype dtype = src->dtype;
    if (dtype == TENSOR_C64) dtype = TENSOR_F32;
    if (dtype == TENSOR_C128) dtype = TENSOR_F64;
    tensor_storage_ptr dst =
        tensor_new_storage(dtype, src->shape, error, src->device);
    if (!dst)
        return false;
    const std::size_t count = src->count();
    if (src->is_contiguous()) {
        if (src->dtype == TENSOR_C64) {
            const float *in = reinterpret_cast<const float *>(
                src->host_bytes() + src->offset);
            float *target = reinterpret_cast<float *>(dst->host_bytes());
            tensor_simd_real_part_c64(in, target, count);
            *out = std::move(dst);
            return true;
        }
        if (src->dtype == TENSOR_C128) {
            const double *in = reinterpret_cast<const double *>(
                src->host_bytes() + src->offset);
            double *target = reinterpret_cast<double *>(dst->host_bytes());
            tensor_simd_real_part_c128(in, target, count);
            *out = std::move(dst);
            return true;
        }
        if (dst->dtype == src->dtype) {
            std::memcpy(dst->host_bytes(), src->host_bytes() + src->offset,
                        count * src->itemsize());
            *out = std::move(dst);
            return true;
        }
    }
    for (std::size_t i = 0; i < count; ++i) {
        double re = 0.0;
        double im = 0.0;
        if (!tensor_read_pair(*src, i, &re, &im)) {
            fail(error, "tensor.index", "invalid tensor component index");
            return false;
        }
        if (!tensor_write_double(*dst, i, re, error))
            return false;
    }
    *out = std::move(dst);
    return true;
}

bool tensor_imag_part(const tensor_storage_ptr &src, tensor_storage_ptr *out,
                      tensor_error *error) {
    if (!src) {
        fail(error, "tensor.shape", "cannot read an empty tensor");
        return false;
    }
    tensor_dtype dtype = src->dtype;
    if (dtype == TENSOR_C64) dtype = TENSOR_F32;
    if (dtype == TENSOR_C128) dtype = TENSOR_F64;
    if (dtype != TENSOR_F32 && dtype != TENSOR_F64)
        dtype = TENSOR_F64;
    tensor_storage_ptr dst =
        tensor_new_storage(dtype, src->shape, error, src->device);
    if (!dst)
        return false;
    const std::size_t count = src->count();
    if (src->is_contiguous()) {
        if (src->dtype == TENSOR_C64) {
            const float *in = reinterpret_cast<const float *>(
                src->host_bytes() + src->offset);
            float *target = reinterpret_cast<float *>(dst->host_bytes());
            tensor_simd_imag_part_c64(in, target, count);
            *out = std::move(dst);
            return true;
        }
        if (src->dtype == TENSOR_C128) {
            const double *in = reinterpret_cast<const double *>(
                src->host_bytes() + src->offset);
            double *target = reinterpret_cast<double *>(dst->host_bytes());
            tensor_simd_imag_part_c128(in, target, count);
            *out = std::move(dst);
            return true;
        }
        std::memset(dst->host_bytes(), 0, dst->nbytes);
        *out = std::move(dst);
        return true;
    }
    for (std::size_t i = 0; i < count; ++i) {
        double re = 0.0;
        double im = 0.0;
        if (!tensor_read_pair(*src, i, &re, &im)) {
            fail(error, "tensor.index", "invalid tensor component index");
            return false;
        }
        if (!tensor_write_double(*dst, i, im, error))
            return false;
    }
    *out = std::move(dst);
    return true;
}

bool tensor_conj(const tensor_storage_ptr &src, tensor_storage_ptr *out,
                 tensor_error *error) {
    if (!src) {
        fail(error, "tensor.shape", "cannot conjugate an empty tensor");
        return false;
    }
    if (!tensor_dtype_is_complex(src->dtype)) {
        tensor_storage_ptr copy = tensor_contiguous_copy(src, error);
        if (!copy)
            return false;
        *out = std::move(copy);
        return true;
    }
    tensor_storage_ptr dst =
        tensor_new_storage(src->dtype, src->shape, error, src->device);
    if (!dst)
        return false;
    const std::size_t count = src->count();
    if (src->is_contiguous()) {
        if (src->dtype == TENSOR_C64) {
            const float *in = reinterpret_cast<const float *>(
                src->host_bytes() + src->offset);
            float *target = reinterpret_cast<float *>(dst->host_bytes());
            tensor_simd_conj_c64(in, target, count);
            *out = std::move(dst);
            return true;
        }
        const double *in = reinterpret_cast<const double *>(
            src->host_bytes() + src->offset);
        double *target = reinterpret_cast<double *>(dst->host_bytes());
        tensor_simd_conj_c128(in, target, count);
        *out = std::move(dst);
        return true;
    }
    for (std::size_t i = 0; i < count; ++i) {
        double re = 0.0;
        double im = 0.0;
        if (!tensor_read_pair(*src, i, &re, &im)) {
            fail(error, "tensor.index", "invalid tensor component index");
            return false;
        }
        if (!tensor_write_pair(*dst, i, re, -im, error))
            return false;
    }
    *out = std::move(dst);
    return true;
}

bool tensor_equal(const tensor_storage &a, const tensor_storage &b) {
    if (a.dtype != b.dtype || a.shape != b.shape)
        return false;
    if (!a.host_accessible() || !b.host_accessible())
        return false;
    const std::size_t count = a.count();
    for (std::size_t i = 0; i < count; ++i) {
        std::size_t left = 0;
        std::size_t right = 0;
        if (!a.flat_byte_offset(i, &left) || !b.flat_byte_offset(i, &right))
            return false;
        const unsigned char *p = a.host_bytes() + left;
        const unsigned char *q = b.host_bytes() + right;
        switch (a.dtype) {
            case TENSOR_F32: {
                float x = 0.0f;
                float y = 0.0f;
                std::memcpy(&x, p, sizeof(x));
                std::memcpy(&y, q, sizeof(y));
                if (!(x == y))
                    return false;
                break;
            }
            case TENSOR_F64: {
                double x = 0.0;
                double y = 0.0;
                std::memcpy(&x, p, sizeof(x));
                std::memcpy(&y, q, sizeof(y));
                if (!(x == y))
                    return false;
                break;
            }
            case TENSOR_I8: {
                std::int8_t x = 0;
                std::int8_t y = 0;
                std::memcpy(&x, p, sizeof(x));
                std::memcpy(&y, q, sizeof(y));
                if (x != y)
                    return false;
                break;
            }
            case TENSOR_U8: {
                std::uint8_t x = 0;
                std::uint8_t y = 0;
                std::memcpy(&x, p, sizeof(x));
                std::memcpy(&y, q, sizeof(y));
                if (x != y)
                    return false;
                break;
            }
            case TENSOR_U16: {
                std::uint16_t x = 0;
                std::uint16_t y = 0;
                std::memcpy(&x, p, sizeof(x));
                std::memcpy(&y, q, sizeof(y));
                if (x != y)
                    return false;
                break;
            }
            case TENSOR_U32: {
                std::uint32_t x = 0;
                std::uint32_t y = 0;
                std::memcpy(&x, p, sizeof(x));
                std::memcpy(&y, q, sizeof(y));
                if (x != y)
                    return false;
                break;
            }
            case TENSOR_I16: {
                std::int16_t x = 0;
                std::int16_t y = 0;
                std::memcpy(&x, p, sizeof(x));
                std::memcpy(&y, q, sizeof(y));
                if (x != y)
                    return false;
                break;
            }
            case TENSOR_F16: {
                std::uint16_t x = 0;
                std::uint16_t y = 0;
                std::memcpy(&x, p, sizeof(x));
                std::memcpy(&y, q, sizeof(y));
                if (!(tensor_half_to_float(x) == tensor_half_to_float(y)))
                    return false;
                break;
            }
            case TENSOR_BF16: {
                std::uint16_t x = 0;
                std::uint16_t y = 0;
                std::memcpy(&x, p, sizeof(x));
                std::memcpy(&y, q, sizeof(y));
                if (!(tensor_bf16_to_float(x) == tensor_bf16_to_float(y)))
                    return false;
                break;
            }
            case TENSOR_I32: {
                std::int32_t x = 0;
                std::int32_t y = 0;
                std::memcpy(&x, p, sizeof(x));
                std::memcpy(&y, q, sizeof(y));
                if (x != y)
                    return false;
                break;
            }
            case TENSOR_I64: {
                std::int64_t x = 0;
                std::int64_t y = 0;
                std::memcpy(&x, p, sizeof(x));
                std::memcpy(&y, q, sizeof(y));
                if (x != y)
                    return false;
                break;
            }
            case TENSOR_C64: {
                float x[2] = {0.0f, 0.0f};
                float y[2] = {0.0f, 0.0f};
                std::memcpy(x, p, sizeof(x));
                std::memcpy(y, q, sizeof(y));
                if (!(x[0] == y[0] && x[1] == y[1]))
                    return false;
                break;
            }
            case TENSOR_C128: {
                double x[2] = {0.0, 0.0};
                double y[2] = {0.0, 0.0};
                std::memcpy(x, p, sizeof(x));
                std::memcpy(y, q, sizeof(y));
                if (!(x[0] == y[0] && x[1] == y[1]))
                    return false;
                break;
            }
        }
    }
    return true;
}

bool tensor_all_close(const tensor_storage &a, const tensor_storage &b,
                      double rtol, double atol) {
    if (a.dtype != b.dtype || a.shape != b.shape)
        return false;
    if (!a.host_accessible() || !b.host_accessible())
        return false;
    if (is_integer_dtype(a.dtype))
        return tensor_equal(a, b);
    const std::size_t count = a.count();
    for (std::size_t i = 0; i < count; ++i) {
        double left_re = 0.0, left_im = 0.0;
        double right_re = 0.0, right_im = 0.0;
        if (!tensor_read_pair(a, i, &left_re, &left_im) ||
            !tensor_read_pair(b, i, &right_re, &right_im))
            return false;
        if (tensor_dtype_is_complex(a.dtype)) {
            const double dr = left_re - right_re;
            const double di = left_im - right_im;
            const double distance = std::hypot(dr, di);
            const double scale = std::hypot(right_re, right_im);
            if (distance == 0.0)
                continue;
            if (std::isnan(distance) || std::isnan(scale))
                return false;
            if (distance > atol + rtol * scale)
                return false;
            continue;
        }
        if (left_re == right_re)
            continue;
        if (std::isnan(left_re) || std::isnan(right_re))
            return false;
        if (std::fabs(left_re - right_re) >
            atol + rtol * std::fabs(right_re))
            return false;
    }
    return true;
}

std::string tensor_to_string(const tensor_storage &storage) {
    std::string out = "<tensor: ";
    out += tensor_dtype_name(storage.dtype);
    out += ", shape=[";
    for (std::size_t i = 0; i < storage.shape.size(); ++i) {
        if (i)
            out += ", ";
        out += std::to_string(storage.shape[i]);
    }
    out += "]>";
    return out;
}

bool tensor_view_from_storage(const tensor_storage &storage,
                              ski_tensor_view *view, tensor_error *error) {
    static_assert(SKI_TENSOR_VIEW_MAX_RANK == kMaxTensorRank,
                  "tensor view rank limit must match tensor rank limit");
    if (!view) {
        fail(error, "tensor.invalid_value", "tensor view output is required");
        return false;
    }
    if (!storage.buffer) {
        fail(error, "tensor.shape", "tensor storage has no buffer");
        return false;
    }
    if (storage.rank() > SKI_TENSOR_VIEW_MAX_RANK) {
        fail(error, "tensor.rank", "tensor rank exceeds view ABI limit");
        return false;
    }
    std::memset(view, 0, sizeof(*view));
    view->abi_version = SKI_TENSOR_VIEW_ABI_VERSION;
    view->struct_size = static_cast<std::uint32_t>(sizeof(ski_tensor_view));
    view->dtype = static_cast<std::uint32_t>(storage.dtype);
    view->rank = static_cast<std::uint32_t>(storage.rank());
    for (std::size_t d = 0; d < storage.rank(); ++d) {
        view->shape[d] = static_cast<std::uint64_t>(storage.shape[d]);
        view->strides[d] = static_cast<std::uint64_t>(storage.strides[d]);
    }
    view->offset = static_cast<std::uint64_t>(storage.offset);
    view->nbytes = static_cast<std::uint64_t>(storage.nbytes);
    view->provider = storage.device.provider.c_str();
    view->device_index = static_cast<std::int32_t>(storage.device.index);
    std::uint32_t flags = 0;
    if (storage.buffer->readonly)
        flags |= SKI_TENSOR_VIEW_FLAG_READONLY;
    if (storage.buffer->host_accessible())
        flags |= SKI_TENSOR_VIEW_FLAG_HOST_ACCESSIBLE;
    if (storage.is_contiguous())
        flags |= SKI_TENSOR_VIEW_FLAG_CONTIGUOUS;
    if (tensor_dtype_is_complex(storage.dtype))
        flags |= SKI_TENSOR_VIEW_FLAG_COMPLEX;
    view->flags = flags;
    view->data = storage.buffer->opaque_data();
    view->buffer_handle =
        const_cast<tensor_buffer *>(storage.buffer.get());
    return true;
}
