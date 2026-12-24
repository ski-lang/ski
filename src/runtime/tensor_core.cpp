#include "tensor.h"
#include "tensor_simd.h"

#include <complex>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <random>
#include <string>
#include <utility>
#include <vector>

namespace {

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

bool is_float_dtype(tensor_dtype dtype) {
    return dtype == TENSOR_F32 || dtype == TENSOR_F64 || dtype == TENSOR_F16 ||
           dtype == TENSOR_BF16;
}

bool mul_overflow(std::size_t a, std::size_t b, std::size_t *out) {
    if (a != 0 && b > std::numeric_limits<std::size_t>::max() / a)
        return true;
    if (out)
        *out = a * b;
    return false;
}

bool checked_add_i64(std::int64_t a, std::int64_t b, std::int64_t *out) {
    if ((b > 0 && a > std::numeric_limits<std::int64_t>::max() - b) ||
        (b < 0 && a < std::numeric_limits<std::int64_t>::min() - b))
        return false;
    *out = a + b;
    return true;
}

bool checked_mul_i64(std::int64_t a, std::int64_t b, std::int64_t *out) {
    if (a == 0 || b == 0) {
        *out = 0;
        return true;
    }
    if (a == -1 && b == std::numeric_limits<std::int64_t>::min())
        return false;
    if (b == -1 && a == std::numeric_limits<std::int64_t>::min())
        return false;
    const std::int64_t result = a * b;
    if (result / b != a)
        return false;
    *out = result;
    return true;
}

bool read_int64(const tensor_storage &storage, std::size_t flat,
                std::int64_t *out) {
    std::size_t byte_offset = 0;
    if (!storage.flat_byte_offset(flat, &byte_offset))
        return false;
    const unsigned char *p = storage.bytes() + byte_offset;
    switch (storage.dtype) {
        case TENSOR_I8: {
            std::int8_t value = 0;
            std::memcpy(&value, p, sizeof(value));
            *out = value;
            return true;
        }
        case TENSOR_U8: {
            std::uint8_t value = 0;
            std::memcpy(&value, p, sizeof(value));
            *out = value;
            return true;
        }
        case TENSOR_U16: {
            std::uint16_t value = 0;
            std::memcpy(&value, p, sizeof(value));
            *out = value;
            return true;
        }
        case TENSOR_U32: {
            std::uint32_t value = 0;
            std::memcpy(&value, p, sizeof(value));
            *out = value;
            return true;
        }
        case TENSOR_I16: {
            std::int16_t value = 0;
            std::memcpy(&value, p, sizeof(value));
            *out = value;
            return true;
        }
        case TENSOR_I32: {
            std::int32_t value = 0;
            std::memcpy(&value, p, sizeof(value));
            *out = value;
            return true;
        }
        case TENSOR_I64: {
            std::memcpy(out, p, sizeof(*out));
            return true;
        }
        default:
            return false;
    }
}

void decode_flat(const std::vector<std::size_t> &shape, std::size_t flat,
                 std::vector<std::size_t> *coords) {
    coords->assign(shape.size(), 0);
    for (std::size_t i = shape.size(); i-- > 0;) {
        if (shape[i] == 0)
            continue;
        (*coords)[i] = flat % shape[i];
        flat /= shape[i];
    }
}

std::size_t encode_flat(const std::vector<std::size_t> &shape,
                        const std::vector<std::size_t> &coords) {
    std::size_t flat = 0;
    for (std::size_t i = 0; i < shape.size(); ++i)
        flat = flat * shape[i] + coords[i];
    return flat;
}

struct sort_entry {
    double real = 0.0;
    std::int64_t integer = 0;
    std::size_t index = 0;
};

bool read_sort_entry(const tensor_storage &storage, std::size_t flat,
                     bool integer_key, sort_entry *entry) {
    entry->index = flat;
    if (integer_key) {
        if (!read_int64(storage, flat, &entry->integer))
            return false;
        entry->real = static_cast<double>(entry->integer);
        return true;
    }
    entry->real = tensor_read_double(storage, flat);
    return true;
}

bool sort_entry_before(const sort_entry &a, const sort_entry &b,
                       bool integer_key, bool descending) {
    if (integer_key) {
        if (a.integer != b.integer)
            return descending ? a.integer > b.integer
                              : a.integer < b.integer;
        return a.index < b.index;
    }
    const bool a_nan = std::isnan(a.real);
    const bool b_nan = std::isnan(b.real);
    if (a_nan || b_nan) {
        if (a_nan != b_nan)
            return b_nan;
        return a.index < b.index;
    }
    if (a.real != b.real)
        return descending ? a.real > b.real : a.real < b.real;
    return a.index < b.index;
}

template <typename T>
void append_le(std::string *out, T value) {
    for (std::size_t i = 0; i < sizeof(T); ++i)
        out->push_back(
            static_cast<char>((static_cast<std::uint64_t>(value) >> (8 * i)) &
                              0xffu));
}

bool read_le32(const std::string &data, std::size_t *pos, std::uint32_t *out) {
    if (*pos + 4 > data.size())
        return false;
    std::uint32_t value = 0;
    for (std::size_t i = 0; i < 4; ++i)
        value |= static_cast<std::uint32_t>(
                     static_cast<unsigned char>(data[*pos + i]))
                 << (8 * i);
    *pos += 4;
    *out = value;
    return true;
}

bool read_le64(const std::string &data, std::size_t *pos, std::uint64_t *out) {
    if (*pos + 8 > data.size())
        return false;
    std::uint64_t value = 0;
    for (std::size_t i = 0; i < 8; ++i)
        value |= static_cast<std::uint64_t>(
                     static_cast<unsigned char>(data[*pos + i]))
                 << (8 * i);
    *pos += 8;
    *out = value;
    return true;
}

std::mt19937_64 &tensor_rng() {
    static thread_local std::mt19937_64 engine(std::random_device{}());
    return engine;
}

} // namespace

template <typename T>
void reduce_axis_contiguous(const T *input, T *output, std::size_t outer,
                            std::size_t axis, std::size_t inner,
                            tensor_axis_op op) {
    const bool mean = op == TENSOR_AXIS_MEAN;
    for (std::size_t o = 0; o < outer; ++o) {
        const T *base = input + o * axis * inner;
        T *target = output + o * inner;
        if (op == TENSOR_AXIS_SUM || mean) {
            for (std::size_t i = 0; i < inner; ++i)
                target[i] = T(0);
            for (std::size_t a = 0; a < axis; ++a) {
                const T *row = base + a * inner;
                for (std::size_t i = 0; i < inner; ++i)
                    target[i] += row[i];
            }
            if (mean) {
                const T divisor = T(axis);
                for (std::size_t i = 0; i < inner; ++i)
                    target[i] /= divisor;
            }
        } else {
            for (std::size_t i = 0; i < inner; ++i)
                target[i] = base[i];
            for (std::size_t a = 1; a < axis; ++a) {
                const T *row = base + a * inner;
                if (op == TENSOR_AXIS_MIN) {
                    for (std::size_t i = 0; i < inner; ++i)
                        if (row[i] < target[i]) target[i] = row[i];
                } else {
                    for (std::size_t i = 0; i < inner; ++i)
                        if (row[i] > target[i]) target[i] = row[i];
                }
            }
        }
    }
}

bool tensor_reduce_axis(const tensor_storage_ptr &src, tensor_axis_op op,
                        std::size_t dim, bool keepdim,
                        tensor_storage_ptr *out, tensor_error *error) {
    if (!src) {
        fail(error, "tensor.shape", "cannot reduce an empty tensor");
        return false;
    }
    if (dim >= src->rank()) {
        fail(error, "tensor.index", "reduction dimension out of range");
        return false;
    }
    if (tensor_dtype_is_complex(src->dtype)) {
        fail(error, "tensor.unsupported_dtype",
             "complex reductions require an explicit real/imag component");
        return false;
    }

    const bool integer = is_integer_dtype(src->dtype);
    const bool arg = op == TENSOR_AXIS_ARGMAX || op == TENSOR_AXIS_ARGMIN;
    const bool mean = op == TENSOR_AXIS_MEAN;
    const std::size_t axis = src->shape[dim];
    if (axis == 0 && op != TENSOR_AXIS_SUM) {
        fail(error, "tensor.shape",
             "reduction over an empty axis has no value");
        return false;
    }

    std::vector<std::size_t> out_shape = src->shape;
    if (keepdim)
        out_shape[dim] = 1;
    else
        out_shape.erase(out_shape.begin() + static_cast<std::ptrdiff_t>(dim));

    tensor_dtype out_dtype = src->dtype;
    if (arg)
        out_dtype = TENSOR_I64;
    else if (mean && integer)
        out_dtype = TENSOR_F64;

    tensor_storage_ptr dst = tensor_new_storage(out_dtype, out_shape, error);
    if (!dst)
        return false;

    /* Contiguous float inputs: walk the (outer, axis, inner) layout directly
     * instead of decoding coordinates per element. */
    if (!integer && !arg && src->is_contiguous() &&
        (src->dtype == TENSOR_F32 || src->dtype == TENSOR_F64)) {
        std::size_t outer = 1;
        std::size_t inner = 1;
        for (std::size_t d = 0; d < dim; ++d)
            outer *= src->shape[d];
        for (std::size_t d = dim + 1; d < src->rank(); ++d)
            inner *= src->shape[d];
        /* Reducing the last axis: the axis elements are contiguous, so use
         * the existing SIMD reduction kernels. */
        if (inner == 1) {
            if (src->dtype == TENSOR_F64) {
                const double *in = reinterpret_cast<const double *>(
                    src->bytes() + src->offset);
                double *target = reinterpret_cast<double *>(dst->bytes());
                for (std::size_t o = 0; o < outer; ++o) {
                    const double *base = in + o * axis;
                    if (op == TENSOR_AXIS_SUM)
                        target[o] = tensor_simd_sum_f64(base, axis);
                    else if (op == TENSOR_AXIS_MEAN)
                        target[o] = tensor_simd_sum_f64(base, axis) /
                                    static_cast<double>(axis);
                    else if (op == TENSOR_AXIS_MIN)
                        target[o] = tensor_simd_min_f64(base, axis);
                    else
                        target[o] = tensor_simd_max_f64(base, axis);
                }
            } else {
                const float *in = reinterpret_cast<const float *>(
                    src->bytes() + src->offset);
                float *target = reinterpret_cast<float *>(dst->bytes());
                for (std::size_t o = 0; o < outer; ++o) {
                    const float *base = in + o * axis;
                    if (op == TENSOR_AXIS_SUM)
                        target[o] = static_cast<float>(
                            tensor_simd_sum_f32(base, axis));
                    else if (op == TENSOR_AXIS_MEAN)
                        target[o] = static_cast<float>(
                            tensor_simd_sum_f32(base, axis) /
                            static_cast<double>(axis));
                    else if (op == TENSOR_AXIS_MIN)
                        target[o] = static_cast<float>(
                            tensor_simd_min_f32(base, axis));
                    else
                        target[o] = static_cast<float>(
                            tensor_simd_max_f32(base, axis));
                }
            }
            *out = std::move(dst);
            return true;
        }
        if (src->dtype == TENSOR_F32) {
            reduce_axis_contiguous(
                reinterpret_cast<const float *>(src->bytes() + src->offset),
                reinterpret_cast<float *>(dst->bytes()), outer, axis, inner,
                op);
        } else {
            reduce_axis_contiguous(
                reinterpret_cast<const double *>(src->bytes() + src->offset),
                reinterpret_cast<double *>(dst->bytes()), outer, axis, inner,
                op);
        }
        *out = std::move(dst);
        return true;
    }

    const std::size_t out_count = dst->count();
    std::vector<std::size_t> out_coords;
    std::vector<std::size_t> src_coords;
    for (std::size_t slot = 0; slot < out_count; ++slot) {
        decode_flat(out_shape, slot, &out_coords);
        if (keepdim) {
            src_coords = out_coords;
        } else {
            src_coords = out_coords;
            src_coords.insert(src_coords.begin() +
                                  static_cast<std::ptrdiff_t>(dim),
                              0);
        }

        bool initialized = false;
        double dsum = 0.0;
        std::int64_t isum = 0;
        double dbest = 0.0;
        std::int64_t ibest = 0;
        std::int64_t best_index = 0;

        for (std::size_t k = 0; k < axis; ++k) {
            src_coords[dim] = k;
            const std::size_t flat = encode_flat(src->shape, src_coords);
            if (!initialized) {
                initialized = true;
                best_index = static_cast<std::int64_t>(k);
                if (integer) {
                    if (!read_int64(*src, flat, &ibest)) {
                        fail(error, "tensor.index",
                             "invalid tensor element index");
                        return false;
                    }
                    isum = ibest;
                    dbest = static_cast<double>(ibest);
                } else {
                    dbest = tensor_read_double(*src, flat);
                    dsum = dbest;
                }
                continue;
            }
            if (integer) {
                std::int64_t value = 0;
                if (!read_int64(*src, flat, &value)) {
                    fail(error, "tensor.index", "invalid tensor element index");
                    return false;
                }
                if (op == TENSOR_AXIS_SUM || mean) {
                    if (!checked_add_i64(isum, value, &isum)) {
                        fail(error, "tensor.overflow",
                             "integer reduction overflow");
                        return false;
                    }
                } else if (op == TENSOR_AXIS_MIN && value < ibest) {
                    ibest = value;
                    dbest = static_cast<double>(value);
                } else if (op == TENSOR_AXIS_MAX && value > ibest) {
                    ibest = value;
                    dbest = static_cast<double>(value);
                } else if (op == TENSOR_AXIS_ARGMAX && value > ibest) {
                    ibest = value;
                    best_index = static_cast<std::int64_t>(k);
                } else if (op == TENSOR_AXIS_ARGMIN && value < ibest) {
                    ibest = value;
                    best_index = static_cast<std::int64_t>(k);
                }
            } else {
                const double value = tensor_read_double(*src, flat);
                if (op == TENSOR_AXIS_SUM || mean) {
                    dsum += value;
                } else if (op == TENSOR_AXIS_MIN && value < dbest) {
                    dbest = value;
                } else if (op == TENSOR_AXIS_MAX && value > dbest) {
                    dbest = value;
                } else if (op == TENSOR_AXIS_ARGMAX && value > dbest) {
                    dbest = value;
                    best_index = static_cast<std::int64_t>(k);
                } else if (op == TENSOR_AXIS_ARGMIN && value < dbest) {
                    dbest = value;
                    best_index = static_cast<std::int64_t>(k);
                }
            }
        }

        if (arg) {
            if (!tensor_write_int64(*dst, slot, best_index, error))
                return false;
            continue;
        }
        if (out_dtype == TENSOR_F64 && (mean || !integer)) {
            double value = 0.0;
            if (mean)
                value = integer ? static_cast<double>(isum) /
                                      static_cast<double>(axis)
                                : dsum / static_cast<double>(axis);
            else if (op == TENSOR_AXIS_SUM)
                value = dsum;
            else
                value = dbest;
            if (!tensor_write_double(*dst, slot, value, error))
                return false;
            continue;
        }
        if (integer) {
            std::int64_t value = 0;
            if (op == TENSOR_AXIS_SUM)
                value = isum;
            else if (op == TENSOR_AXIS_MIN || op == TENSOR_AXIS_MAX)
                value = ibest;
            if (!tensor_write_int64(*dst, slot, value, error))
                return false;
        } else {
            double value = 0.0;
            if (op == TENSOR_AXIS_SUM)
                value = dsum;
            else if (mean)
                value = dsum / static_cast<double>(axis);
            else
                value = dbest;
            if (!tensor_write_double(*dst, slot, value, error))
                return false;
        }
    }

    *out = std::move(dst);
    return true;
}

bool tensor_arg_reduce_flat(const tensor_storage_ptr &src, bool want_max,
                            std::int64_t *out, tensor_error *error) {
    if (!src || src->count() == 0) {
        fail(error, "tensor.shape", "arg reduction of an empty tensor");
        return false;
    }
    if (tensor_dtype_is_complex(src->dtype)) {
        fail(error, "tensor.unsupported_dtype",
             "complex arg reductions are not supported");
        return false;
    }
    const bool integer = is_integer_dtype(src->dtype);
    std::int64_t best_index = 0;
    if (integer) {
        std::int64_t best = 0;
        if (!read_int64(*src, 0, &best)) {
            fail(error, "tensor.index", "invalid tensor element index");
            return false;
        }
        for (std::size_t i = 1; i < src->count(); ++i) {
            std::int64_t value = 0;
            if (!read_int64(*src, i, &value)) {
                fail(error, "tensor.index", "invalid tensor element index");
                return false;
            }
            if ((want_max && value > best) || (!want_max && value < best)) {
                best = value;
                best_index = static_cast<std::int64_t>(i);
            }
        }
    } else {
        double best = tensor_read_double(*src, 0);
        for (std::size_t i = 1; i < src->count(); ++i) {
            const double value = tensor_read_double(*src, i);
            if ((want_max && value > best) || (!want_max && value < best)) {
                best = value;
                best_index = static_cast<std::int64_t>(i);
            }
        }
    }
    *out = best_index;
    return true;
}

bool tensor_permute_view(const tensor_storage_ptr &src,
                         const std::vector<std::size_t> &axes,
                         tensor_storage_ptr *out, tensor_error *error) {
    if (!src) {
        fail(error, "tensor.shape", "cannot permute an empty tensor");
        return false;
    }
    if (axes.size() != src->rank()) {
        fail(error, "tensor.rank",
             "permute axes length must match the tensor rank");
        return false;
    }
    std::vector<bool> seen(src->rank(), false);
    std::vector<std::size_t> shape;
    std::vector<std::size_t> strides;
    shape.reserve(axes.size());
    strides.reserve(axes.size());
    for (std::size_t axis : axes) {
        if (axis >= src->rank() || seen[axis]) {
            fail(error, "tensor.index",
                 "permute axes must be a permutation of all dimensions");
            return false;
        }
        seen[axis] = true;
        shape.push_back(src->shape[axis]);
        strides.push_back(src->strides[axis]);
    }
    *out = tensor_make_view(src, std::move(shape), std::move(strides),
                            src->offset, error);
    return *out != nullptr;
}

bool tensor_squeeze_view(const tensor_storage_ptr &src,
                         const std::vector<std::size_t> &dims,
                         tensor_storage_ptr *out, tensor_error *error) {
    if (!src) {
        fail(error, "tensor.shape", "cannot squeeze an empty tensor");
        return false;
    }
    std::vector<bool> remove(src->rank(), false);
    if (dims.empty()) {
        for (std::size_t i = 0; i < src->rank(); ++i)
            remove[i] = src->shape[i] == 1;
    } else {
        for (std::size_t dim : dims) {
            if (dim >= src->rank()) {
                fail(error, "tensor.index", "squeeze dimension out of range");
                return false;
            }
            if (src->shape[dim] != 1) {
                fail(error, "tensor.shape",
                     "squeeze dimension must have size 1");
                return false;
            }
            remove[dim] = true;
        }
    }
    std::vector<std::size_t> shape;
    std::vector<std::size_t> strides;
    for (std::size_t i = 0; i < src->rank(); ++i) {
        if (remove[i])
            continue;
        shape.push_back(src->shape[i]);
        strides.push_back(src->strides[i]);
    }
    *out = tensor_make_view(src, std::move(shape), std::move(strides),
                            src->offset, error);
    return *out != nullptr;
}

bool tensor_unsqueeze_view(const tensor_storage_ptr &src, std::size_t dim,
                           tensor_storage_ptr *out, tensor_error *error) {
    if (!src) {
        fail(error, "tensor.shape", "cannot unsqueeze an empty tensor");
        return false;
    }
    if (dim > src->rank()) {
        fail(error, "tensor.index", "unsqueeze dimension out of range");
        return false;
    }
    std::size_t stride = 1;
    if (dim < src->rank()) {
        const std::size_t extent =
            src->shape[dim] == 0 ? 1 : src->shape[dim];
        if (mul_overflow(src->strides[dim], extent, &stride)) {
            fail(error, "tensor.shape", "unsqueeze stride overflows");
            return false;
        }
    }
    std::vector<std::size_t> shape = src->shape;
    std::vector<std::size_t> strides = src->strides;
    shape.insert(shape.begin() + static_cast<std::ptrdiff_t>(dim), 1);
    strides.insert(strides.begin() + static_cast<std::ptrdiff_t>(dim), stride);
    *out = tensor_make_view(src, std::move(shape), std::move(strides),
                            src->offset, error);
    return *out != nullptr;
}

bool tensor_slice_multi_view(const tensor_storage_ptr &src,
                             const std::vector<std::size_t> &starts,
                             const std::vector<std::size_t> &stops,
                             tensor_storage_ptr *out, tensor_error *error) {
    if (!src) {
        fail(error, "tensor.shape", "cannot slice an empty tensor");
        return false;
    }
    if (starts.size() != src->rank() || stops.size() != src->rank()) {
        fail(error, "tensor.rank",
             "slice_multi ranges must match the tensor rank");
        return false;
    }
    std::vector<std::size_t> shape = src->shape;
    std::size_t offset = src->offset;
    for (std::size_t i = 0; i < src->rank(); ++i) {
        if (starts[i] > stops[i] || stops[i] > src->shape[i]) {
            fail(error, "tensor.index",
                 "slice_multi range is out of bounds");
            return false;
        }
        shape[i] = stops[i] - starts[i];
        if (starts[i] == 0)
            continue;
        std::size_t delta = 0;
        if (mul_overflow(starts[i], src->strides[i], &delta) ||
            mul_overflow(delta, src->itemsize(), &delta) ||
            delta > std::numeric_limits<std::size_t>::max() - offset) {
            fail(error, "tensor.shape",
                 "slice_multi offset overflows address space");
            return false;
        }
        offset += delta;
    }
    *out = tensor_make_view(src, std::move(shape), src->strides, offset,
                            error);
    return *out != nullptr;
}

bool tensor_take(const tensor_storage_ptr &src,
                 const std::vector<std::int64_t> &indices,
                 const std::vector<std::size_t> &out_shape,
                 tensor_storage_ptr *out, tensor_error *error) {
    if (!src) {
        fail(error, "tensor.shape", "cannot take from an empty tensor");
        return false;
    }
    std::size_t count = 0;
    if (!tensor_numel(out_shape, &count, error))
        return false;
    if (count != indices.size()) {
        fail(error, "tensor.shape",
             "take output shape does not match the index count");
        return false;
    }
    tensor_storage_ptr dst = tensor_new_storage(src->dtype, out_shape, error);
    if (!dst)
        return false;
    const std::size_t itemsize = src->itemsize();
    for (std::size_t i = 0; i < indices.size(); ++i) {
        const std::int64_t index = indices[i];
        if (index < 0 ||
            static_cast<std::uint64_t>(index) >=
                static_cast<std::uint64_t>(src->count())) {
            fail(error, "tensor.index", "take index out of range");
            return false;
        }
        std::size_t from = 0;
        if (!src->flat_byte_offset(static_cast<std::size_t>(index), &from)) {
            fail(error, "tensor.index", "invalid take index");
            return false;
        }
        std::memcpy(dst->bytes() + i * itemsize, src->bytes() + from, itemsize);
    }
    *out = std::move(dst);
    return true;
}

bool tensor_read_at(const tensor_storage_ptr &src,
                    const std::vector<std::size_t> &indices, double *real,
                    double *imag, tensor_error *error) {
    if (!src) {
        fail(error, "tensor.shape", "cannot index an empty tensor");
        return false;
    }
    if (indices.size() != src->rank()) {
        fail(error, "tensor.rank",
             "multi-index length must match the tensor rank");
        return false;
    }
    std::size_t flat = 0;
    for (std::size_t i = 0; i < indices.size(); ++i) {
        if (indices[i] >= src->shape[i]) {
            fail(error, "tensor.index", "tensor index out of range");
            return false;
        }
        flat = flat * src->shape[i] + indices[i];
    }
    if (!tensor_read_pair(*src, flat, real, imag)) {
        fail(error, "tensor.index", "invalid tensor element index");
        return false;
    }
    return true;
}

bool tensor_unary(const tensor_storage_ptr &src, tensor_unary_op op,
                  tensor_storage_ptr *out, tensor_error *error) {
    if (!src) {
        fail(error, "tensor.shape", "cannot transform an empty tensor");
        return false;
    }
    const bool complex = tensor_dtype_is_complex(src->dtype);
    if (complex && op != TENSOR_UNARY_ABS && op != TENSOR_UNARY_EXP &&
        op != TENSOR_UNARY_LOG && op != TENSOR_UNARY_SQRT) {
        fail(error, "tensor.unsupported_dtype",
             "unsupported complex unary transform");
        return false;
    }
    if (!complex && !is_float_dtype(src->dtype) && op != TENSOR_UNARY_ABS) {
        fail(error, "tensor.unsupported_dtype",
             "unary transform requires a floating dtype; use astype first");
        return false;
    }
    const tensor_dtype out_dtype =
        complex && op == TENSOR_UNARY_ABS ? TENSOR_F64 : src->dtype;
    tensor_storage_ptr dst = tensor_new_storage(out_dtype, src->shape, error);
    if (!dst)
        return false;
    const std::size_t count = src->count();
    if (complex && src->is_contiguous()) {
        auto apply = [&](std::complex<double> z) {
            switch (op) {
                case TENSOR_UNARY_EXP: return std::exp(z);
                case TENSOR_UNARY_LOG: return std::log(z);
                case TENSOR_UNARY_SQRT: return std::sqrt(z);
                default: return std::complex<double>(std::abs(z), 0.0);
            }
        };
        if (src->dtype == TENSOR_C64) {
            const float *in = reinterpret_cast<const float *>(
                src->bytes() + src->offset);
            if (out_dtype == TENSOR_F64) {
                double *target = reinterpret_cast<double *>(dst->bytes());
                for (std::size_t i = 0; i < count; ++i)
                    target[i] = std::abs(
                        std::complex<double>(in[2 * i], in[2 * i + 1]));
            } else {
                float *target = reinterpret_cast<float *>(dst->bytes());
                for (std::size_t i = 0; i < count; ++i) {
                    std::complex<double> result = apply(
                        std::complex<double>(in[2 * i], in[2 * i + 1]));
                    target[2 * i] = (float)result.real();
                    target[2 * i + 1] = (float)result.imag();
                }
            }
        } else {
            const double *in = reinterpret_cast<const double *>(
                src->bytes() + src->offset);
            if (out_dtype == TENSOR_F64 && op == TENSOR_UNARY_ABS) {
                double *target = reinterpret_cast<double *>(dst->bytes());
                for (std::size_t i = 0; i < count; ++i)
                    target[i] = std::abs(
                        std::complex<double>(in[2 * i], in[2 * i + 1]));
            } else {
                double *target = reinterpret_cast<double *>(dst->bytes());
                for (std::size_t i = 0; i < count; ++i) {
                    std::complex<double> result = apply(
                        std::complex<double>(in[2 * i], in[2 * i + 1]));
                    target[2 * i] = result.real();
                    target[2 * i + 1] = result.imag();
                }
            }
        }
        *out = std::move(dst);
        return true;
    }
    /* Contiguous real inputs: direct pointer loop so the compiler can
     * vectorize and no per-element offset is recomputed. */
    if (!complex && src->is_contiguous() &&
        (src->dtype == TENSOR_F32 || src->dtype == TENSOR_F64)) {
        if (src->dtype == TENSOR_F32) {
            const float *in = reinterpret_cast<const float *>(
                src->bytes() + src->offset);
            float *target = reinterpret_cast<float *>(dst->bytes());
            if (op == TENSOR_UNARY_ABS || op == TENSOR_UNARY_SQRT) {
                tensor_simd_unary_f32(in, target, count, (int)op);
            } else if (op == TENSOR_UNARY_EXP) {
                tensor_simd_exp_f32(in, target, count);
            } else if (op == TENSOR_UNARY_LOG) {
                tensor_simd_log_f32(in, target, count);
            } else if (op == TENSOR_UNARY_TANH) {
                tensor_simd_tanh_f32(in, target, count);
            } else if (op == TENSOR_UNARY_SIN) {
                tensor_simd_sin_f32(in, target, count);
            } else {
                tensor_simd_cos_f32(in, target, count);
            }
        } else {
            const double *in = reinterpret_cast<const double *>(
                src->bytes() + src->offset);
            double *target = reinterpret_cast<double *>(dst->bytes());
            if (op == TENSOR_UNARY_ABS || op == TENSOR_UNARY_SQRT) {
                tensor_simd_unary_f64(in, target, count, (int)op);
            } else if (op == TENSOR_UNARY_EXP) {
                tensor_simd_exp_f64(in, target, count);
            } else if (op == TENSOR_UNARY_LOG) {
                tensor_simd_log_f64(in, target, count);
            } else if (op == TENSOR_UNARY_TANH) {
                tensor_simd_tanh_f64(in, target, count);
            } else if (op == TENSOR_UNARY_SIN) {
                tensor_simd_sin_f64(in, target, count);
            } else {
                tensor_simd_cos_f64(in, target, count);
            }
        }
        *out = std::move(dst);
        return true;
    }
    for (std::size_t i = 0; i < count; ++i) {
        if (complex) {
            double re = 0.0;
            double im = 0.0;
            if (!tensor_read_pair(*src, i, &re, &im)) {
                fail(error, "tensor.index", "invalid tensor element index");
                return false;
            }
            if (op == TENSOR_UNARY_ABS) {
                if (!tensor_write_double(*dst, i, std::hypot(re, im), error))
                    return false;
                continue;
            }
            std::complex<double> z(re, im);
            std::complex<double> result =
                op == TENSOR_UNARY_EXP
                    ? std::exp(z)
                    : (op == TENSOR_UNARY_LOG ? std::log(z) : std::sqrt(z));
            if (!tensor_write_pair(*dst, i, result.real(), result.imag(),
                                   error))
                return false;
            continue;
        }
        if (is_integer_dtype(src->dtype)) {
            std::int64_t value = 0;
            if (!read_int64(*src, i, &value)) {
                fail(error, "tensor.index", "invalid tensor element index");
                return false;
            }
            if (value == std::numeric_limits<std::int64_t>::min()) {
                fail(error, "tensor.overflow", "integer abs overflow");
                return false;
            }
            if (value < 0)
                value = -value;
            if (!tensor_write_int64(*dst, i, value, error))
                return false;
            continue;
        }
        double value = tensor_read_double(*src, i);
        switch (op) {
            case TENSOR_UNARY_ABS: value = std::fabs(value); break;
            case TENSOR_UNARY_SQRT: value = std::sqrt(value); break;
            case TENSOR_UNARY_EXP: value = std::exp(value); break;
            case TENSOR_UNARY_LOG: value = std::log(value); break;
            case TENSOR_UNARY_TANH: value = std::tanh(value); break;
            case TENSOR_UNARY_SIN: value = std::sin(value); break;
            case TENSOR_UNARY_COS: value = std::cos(value); break;
        }
        if (!tensor_write_double(*dst, i, value, error))
            return false;
    }
    *out = std::move(dst);
    return true;
}

bool tensor_pow(const tensor_storage_ptr &a, const tensor_storage_ptr &b,
                tensor_storage_ptr *out, tensor_error *error) {
    if (!a || !b) {
        fail(error, "tensor.shape", "cannot exponentiate an empty tensor");
        return false;
    }
    if (a->dtype != b->dtype) {
        fail(error, "tensor.dtype_mismatch",
             "tensor.pow operands must have the same dtype");
        return false;
    }
    if (a->shape != b->shape) {
        fail(error, "tensor.shape_mismatch",
             "tensor.pow operands must have the same shape");
        return false;
    }
    tensor_storage_ptr dst = tensor_new_storage(a->dtype, a->shape, error);
    if (!dst)
        return false;
    const std::size_t count = a->count();
    if (tensor_dtype_is_complex(a->dtype)) {
        if (a->is_contiguous() && b->is_contiguous()) {
            if (a->dtype == TENSOR_C64) {
                const float *base = reinterpret_cast<const float *>(
                    a->bytes() + a->offset);
                const float *exponent = reinterpret_cast<const float *>(
                    b->bytes() + b->offset);
                float *target = reinterpret_cast<float *>(dst->bytes());
                for (std::size_t i = 0; i < count; ++i) {
                    std::complex<double> result = std::pow(
                        std::complex<double>(base[2 * i], base[2 * i + 1]),
                        std::complex<double>(exponent[2 * i],
                                             exponent[2 * i + 1]));
                    target[2 * i] = (float)result.real();
                    target[2 * i + 1] = (float)result.imag();
                }
            } else {
                const double *base = reinterpret_cast<const double *>(
                    a->bytes() + a->offset);
                const double *exponent = reinterpret_cast<const double *>(
                    b->bytes() + b->offset);
                double *target = reinterpret_cast<double *>(dst->bytes());
                for (std::size_t i = 0; i < count; ++i) {
                    std::complex<double> result = std::pow(
                        std::complex<double>(base[2 * i], base[2 * i + 1]),
                        std::complex<double>(exponent[2 * i],
                                             exponent[2 * i + 1]));
                    target[2 * i] = result.real();
                    target[2 * i + 1] = result.imag();
                }
            }
            *out = std::move(dst);
            return true;
        }
        for (std::size_t i = 0; i < count; ++i) {
            double ar = 0.0, ai = 0.0, br = 0.0, bi = 0.0;
            if (!tensor_read_pair(*a, i, &ar, &ai) ||
                !tensor_read_pair(*b, i, &br, &bi)) {
                fail(error, "tensor.index", "invalid tensor element index");
                return false;
            }
            std::complex<double> result = std::pow(
                std::complex<double>(ar, ai), std::complex<double>(br, bi));
            if (!tensor_write_pair(*dst, i, result.real(), result.imag(),
                                   error))
                return false;
        }
        *out = std::move(dst);
        return true;
    }
    if (is_integer_dtype(a->dtype)) {
        for (std::size_t i = 0; i < count; ++i) {
            std::int64_t base = 0;
            std::int64_t exponent = 0;
            if (!read_int64(*a, i, &base) || !read_int64(*b, i, &exponent)) {
                fail(error, "tensor.index", "invalid tensor element index");
                return false;
            }
            if (exponent < 0) {
                fail(error, "tensor.invalid_value",
                     "integer tensor.pow requires non-negative exponents");
                return false;
            }
            std::int64_t result = 1;
            std::int64_t factor = base;
            std::uint64_t power = static_cast<std::uint64_t>(exponent);
            bool overflow = false;
            while (power != 0) {
                if ((power & 1u) != 0 && !checked_mul_i64(result, factor,
                                                          &result)) {
                    overflow = true;
                    break;
                }
                power >>= 1;
                if (power != 0 &&
                    !checked_mul_i64(factor, factor, &factor)) {
                    overflow = true;
                    break;
                }
            }
            if (overflow) {
                fail(error, "tensor.overflow", "integer power overflow");
                return false;
            }
            if (!tensor_write_int64(*dst, i, result, error))
                return false;
        }
        *out = std::move(dst);
        return true;
    }
    if (a->is_contiguous() && b->is_contiguous() &&
        a->dtype == TENSOR_F32) {
        const float *lhs = reinterpret_cast<const float *>(
            a->bytes() + a->offset);
        const float *rhs = reinterpret_cast<const float *>(
            b->bytes() + b->offset);
        float *target = reinterpret_cast<float *>(dst->bytes());
        for (std::size_t i = 0; i < count; ++i)
            target[i] = (float)std::pow((double)lhs[i], (double)rhs[i]);
        *out = std::move(dst);
        return true;
    }
    if (a->is_contiguous() && b->is_contiguous() &&
        a->dtype == TENSOR_F64) {
        const double *lhs = reinterpret_cast<const double *>(
            a->bytes() + a->offset);
        const double *rhs = reinterpret_cast<const double *>(
            b->bytes() + b->offset);
        double *target = reinterpret_cast<double *>(dst->bytes());
        for (std::size_t i = 0; i < count; ++i)
            target[i] = std::pow(lhs[i], rhs[i]);
        *out = std::move(dst);
        return true;
    }
    for (std::size_t i = 0; i < count; ++i) {
        const double base = tensor_read_double(*a, i);
        const double exponent = tensor_read_double(*b, i);
        if (!tensor_write_double(*dst, i, std::pow(base, exponent), error))
            return false;
    }
    *out = std::move(dst);
    return true;
}

bool tensor_atan2(const tensor_storage_ptr &y, const tensor_storage_ptr &x,
                  tensor_storage_ptr *out, tensor_error *error) {
    if (!y || !x) {
        fail(error, "tensor.shape", "atan2 requires two tensors");
        return false;
    }
    if (y->shape != x->shape) {
        fail(error, "tensor.shape_mismatch",
             "atan2 operands must have the same shape");
        return false;
    }
    if (y->dtype != x->dtype) {
        fail(error, "tensor.dtype_mismatch",
             "atan2 operands must have the same dtype");
        return false;
    }
    if (y->dtype != TENSOR_F32 && y->dtype != TENSOR_F64) {
        fail(error, "tensor.unsupported_dtype",
             "atan2 requires f32 or f64");
        return false;
    }
    tensor_storage_ptr dst = tensor_new_storage(y->dtype, y->shape, error);
    if (!dst)
        return false;
    const std::size_t count = y->count();
    if (y->is_contiguous() && x->is_contiguous()) {
        if (y->dtype == TENSOR_F32) {
            const float *yy = reinterpret_cast<const float *>(
                y->bytes() + y->offset);
            const float *xx = reinterpret_cast<const float *>(
                x->bytes() + x->offset);
            float *target = reinterpret_cast<float *>(dst->bytes());
            for (std::size_t i = 0; i < count; ++i)
                target[i] = static_cast<float>(
                    std::atan2((double)yy[i], (double)xx[i]));
        } else {
            const double *yy = reinterpret_cast<const double *>(
                y->bytes() + y->offset);
            const double *xx = reinterpret_cast<const double *>(
                x->bytes() + x->offset);
            double *target = reinterpret_cast<double *>(dst->bytes());
            for (std::size_t i = 0; i < count; ++i)
                target[i] = std::atan2(yy[i], xx[i]);
        }
        *out = std::move(dst);
        return true;
    }
    for (std::size_t i = 0; i < count; ++i) {
        if (!tensor_write_double(
                *dst, i,
                std::atan2(tensor_read_double(*y, i),
                           tensor_read_double(*x, i)),
                error))
            return false;
    }
    *out = std::move(dst);
    return true;
}

bool tensor_where(const tensor_storage_ptr &cond, const tensor_storage_ptr &a,
                  const tensor_storage_ptr &b, tensor_storage_ptr *out,
                  tensor_error *error) {
    if (!cond || !a || !b) {
        fail(error, "tensor.shape", "tensor.where requires three tensors");
        return false;
    }
    if (cond->shape != a->shape || cond->shape != b->shape) {
        fail(error, "tensor.shape_mismatch",
             "tensor.where operands must have the same shape");
        return false;
    }
    if (a->dtype != b->dtype) {
        fail(error, "tensor.dtype_mismatch",
             "tensor.where branches must have the same dtype");
        return false;
    }
    if (tensor_dtype_is_complex(a->dtype) ||
        tensor_dtype_is_complex(cond->dtype)) {
        fail(error, "tensor.unsupported_dtype",
             "complex tensor.where is not supported");
        return false;
    }
    tensor_storage_ptr dst = tensor_new_storage(a->dtype, a->shape, error);
    if (!dst)
        return false;
    const bool integer = is_integer_dtype(a->dtype);
    if (!integer && cond->is_contiguous() && a->is_contiguous() &&
        b->is_contiguous() && a->dtype == TENSOR_F32 &&
        cond->dtype == TENSOR_F32) {
        const float *condition = reinterpret_cast<const float *>(
            cond->bytes() + cond->offset);
        const float *left = reinterpret_cast<const float *>(
            a->bytes() + a->offset);
        const float *right = reinterpret_cast<const float *>(
            b->bytes() + b->offset);
        float *target = reinterpret_cast<float *>(dst->bytes());
        for (std::size_t i = 0; i < cond->count(); ++i)
            target[i] = condition[i] != 0.0f ? left[i] : right[i];
        *out = std::move(dst);
        return true;
    }
    if (!integer && cond->is_contiguous() && a->is_contiguous() &&
        b->is_contiguous() && a->dtype == TENSOR_F64 &&
        cond->dtype == TENSOR_F64) {
        const double *condition = reinterpret_cast<const double *>(
            cond->bytes() + cond->offset);
        const double *left = reinterpret_cast<const double *>(
            a->bytes() + a->offset);
        const double *right = reinterpret_cast<const double *>(
            b->bytes() + b->offset);
        double *target = reinterpret_cast<double *>(dst->bytes());
        for (std::size_t i = 0; i < cond->count(); ++i)
            target[i] = condition[i] != 0.0 ? left[i] : right[i];
        *out = std::move(dst);
        return true;
    }
    for (std::size_t i = 0; i < cond->count(); ++i) {
        const bool take_a = tensor_read_double(*cond, i) != 0.0;
        if (integer) {
            std::int64_t value = 0;
            if (!read_int64(take_a ? *a : *b, i, &value)) {
                fail(error, "tensor.index", "invalid tensor element index");
                return false;
            }
            if (!tensor_write_int64(*dst, i, value, error))
                return false;
        } else {
            const double value =
                tensor_read_double(take_a ? *a : *b, i);
            if (!tensor_write_double(*dst, i, value, error))
                return false;
        }
    }
    *out = std::move(dst);
    return true;
}

bool tensor_clamp(const tensor_storage_ptr &src, bool has_min, double min_value,
                  bool has_max, double max_value, tensor_storage_ptr *out,
                  tensor_error *error) {
    if (!src) {
        fail(error, "tensor.shape", "cannot clamp an empty tensor");
        return false;
    }
    if (tensor_dtype_is_complex(src->dtype)) {
        fail(error, "tensor.unsupported_dtype",
             "complex tensor.clamp is not supported");
        return false;
    }
    if (has_min && has_max && min_value > max_value) {
        fail(error, "tensor.invalid_value",
             "tensor.clamp lower bound exceeds upper bound");
        return false;
    }
    tensor_storage_ptr dst = tensor_new_storage(src->dtype, src->shape, error);
    if (!dst)
        return false;
    if (src->is_contiguous() &&
        (src->dtype == TENSOR_F32 || src->dtype == TENSOR_F64)) {
        const std::size_t count = src->count();
        if (src->dtype == TENSOR_F32) {
            const float *in = reinterpret_cast<const float *>(
                src->bytes() + src->offset);
            float *target = reinterpret_cast<float *>(dst->bytes());
            tensor_simd_clamp_f32(in, target, count, has_min,
                                  (float)min_value, has_max,
                                  (float)max_value);
        } else {
            const double *in = reinterpret_cast<const double *>(
                src->bytes() + src->offset);
            double *target = reinterpret_cast<double *>(dst->bytes());
            tensor_simd_clamp_f64(in, target, count, has_min, min_value,
                                  has_max, max_value);
        }
        *out = std::move(dst);
        return true;
    }
    const bool integer = is_integer_dtype(src->dtype);
    const double kI64Min = static_cast<double>(
        std::numeric_limits<std::int64_t>::min());
    const double kI64MaxExclusive = 9223372036854775808.0;
    std::int64_t int_min = std::numeric_limits<std::int64_t>::min();
    std::int64_t int_max = std::numeric_limits<std::int64_t>::max();
    if (integer) {
        if (has_min) {
            if (min_value <= kI64Min)
                int_min = std::numeric_limits<std::int64_t>::min();
            else if (min_value >= kI64MaxExclusive)
                int_min = std::numeric_limits<std::int64_t>::max();
            else
                int_min = static_cast<std::int64_t>(std::ceil(min_value));
        }
        if (has_max) {
            if (max_value <= kI64Min)
                int_max = std::numeric_limits<std::int64_t>::min();
            else if (max_value >= kI64MaxExclusive)
                int_max = std::numeric_limits<std::int64_t>::max();
            else
                int_max = static_cast<std::int64_t>(std::floor(max_value));
        }
        if (has_min && has_max && int_min > int_max) {
            fail(error, "tensor.invalid_value",
                 "tensor.clamp bounds contain no integer");
            return false;
        }
    }
    for (std::size_t i = 0; i < src->count(); ++i) {
        if (integer) {
            std::int64_t value = 0;
            if (!read_int64(*src, i, &value)) {
                fail(error, "tensor.index", "invalid tensor element index");
                return false;
            }
            if (has_min && value < int_min)
                value = int_min;
            if (has_max && value > int_max)
                value = int_max;
            if (!tensor_write_int64(*dst, i, value, error))
                return false;
        } else {
            double value = tensor_read_double(*src, i);
            if (has_min && value < min_value)
                value = min_value;
            if (has_max && value > max_value)
                value = max_value;
            if (!tensor_write_double(*dst, i, value, error))
                return false;
        }
    }
    *out = std::move(dst);
    return true;
}

bool tensor_sort_flat(const tensor_storage_ptr &src, bool descending,
                      tensor_storage_ptr *values, tensor_storage_ptr *indices,
                      tensor_error *error) {
    if (!src) {
        fail(error, "tensor.shape", "cannot sort an empty tensor");
        return false;
    }
    if (tensor_dtype_is_complex(src->dtype)) {
        fail(error, "tensor.unsupported_dtype",
             "complex tensor.sort is not supported");
        return false;
    }
    const bool integer = is_integer_dtype(src->dtype);
    std::vector<sort_entry> entries(src->count());
    for (std::size_t i = 0; i < entries.size(); ++i) {
        if (!read_sort_entry(*src, i, integer, &entries[i])) {
            fail(error, "tensor.index", "invalid tensor element index");
            return false;
        }
    }
    std::stable_sort(entries.begin(), entries.end(),
                     [integer, descending](const sort_entry &left,
                                           const sort_entry &right) {
                         return sort_entry_before(left, right, integer,
                                                  descending);
                     });

    std::vector<std::size_t> shape{entries.size()};
    tensor_storage_ptr out_values =
        tensor_new_storage(src->dtype, shape, error);
    tensor_storage_ptr out_indices =
        tensor_new_storage(TENSOR_I64, shape, error);
    if (!out_values || !out_indices)
        return false;
    for (std::size_t i = 0; i < entries.size(); ++i) {
        const std::size_t from = entries[i].index;
        if (integer) {
            std::int64_t value = 0;
            if (!read_int64(*src, from, &value) ||
                !tensor_write_int64(*out_values, i, value, error))
                return false;
        } else if (!tensor_write_double(*out_values, i,
                                        tensor_read_double(*src, from),
                                        error)) {
            return false;
        }
        if (!tensor_write_int64(*out_indices, i,
                                static_cast<std::int64_t>(from), error))
            return false;
    }
    *values = std::move(out_values);
    *indices = std::move(out_indices);
    return true;
}

bool tensor_sort_axis(const tensor_storage_ptr &src, std::size_t dim,
                      bool descending, tensor_storage_ptr *values,
                      tensor_storage_ptr *indices, tensor_error *error) {
    if (!src) {
        fail(error, "tensor.shape", "cannot sort an empty tensor");
        return false;
    }
    if (dim >= src->rank()) {
        fail(error, "tensor.index", "sort dimension out of range");
        return false;
    }
    if (tensor_dtype_is_complex(src->dtype)) {
        fail(error, "tensor.unsupported_dtype",
             "complex tensor.sort is not supported");
        return false;
    }
    const bool integer = is_integer_dtype(src->dtype);
    const std::size_t axis = src->shape[dim];
    tensor_storage_ptr out_values =
        tensor_new_storage(src->dtype, src->shape, error);
    tensor_storage_ptr out_indices =
        tensor_new_storage(TENSOR_I64, src->shape, error);
    if (!out_values || !out_indices)
        return false;
    if (axis == 0)
        return true;

    std::vector<std::size_t> reduced_shape;
    reduced_shape.reserve(src->rank() - 1);
    for (std::size_t i = 0; i < src->rank(); ++i) {
        if (i != dim)
            reduced_shape.push_back(src->shape[i]);
    }
    std::size_t lanes = 0;
    if (!tensor_numel(reduced_shape, &lanes, error))
        return false;

    std::vector<std::size_t> lane_coords;
    std::vector<std::size_t> coordinates(src->rank(), 0);
    std::vector<sort_entry> entries(axis);
    for (std::size_t lane = 0; lane < lanes; ++lane) {
        decode_flat(reduced_shape, lane, &lane_coords);
        std::size_t cursor = 0;
        for (std::size_t i = 0; i < src->rank(); ++i) {
            if (i == dim)
                coordinates[i] = 0;
            else
                coordinates[i] = lane_coords[cursor++];
        }
        for (std::size_t k = 0; k < axis; ++k) {
            coordinates[dim] = k;
            const std::size_t flat = encode_flat(src->shape, coordinates);
            sort_entry entry;
            entry.index = k;
            if (integer) {
                if (!read_int64(*src, flat, &entry.integer)) {
                    fail(error, "tensor.index", "invalid tensor element index");
                    return false;
                }
                entry.real = static_cast<double>(entry.integer);
            } else {
                entry.real = tensor_read_double(*src, flat);
            }
            entries[k] = entry;
        }
        std::stable_sort(entries.begin(), entries.end(),
                         [integer, descending](const sort_entry &left,
                                               const sort_entry &right) {
                             return sort_entry_before(left, right, integer,
                                                      descending);
                         });
        for (std::size_t k = 0; k < axis; ++k) {
            coordinates[dim] = k;
            const std::size_t flat = encode_flat(src->shape, coordinates);
            if (integer) {
                if (!tensor_write_int64(*out_values, flat,
                                        entries[k].integer, error))
                    return false;
            } else if (!tensor_write_double(*out_values, flat,
                                            entries[k].real, error)) {
                return false;
            }
            if (!tensor_write_int64(
                    *out_indices, flat,
                    static_cast<std::int64_t>(entries[k].index), error))
                return false;
        }
    }
    *values = std::move(out_values);
    *indices = std::move(out_indices);
    return true;
}

bool tensor_to_bytes(const tensor_storage_ptr &src, std::string *out,
                     tensor_error *error) {
    if (!src) {
        fail(error, "tensor.shape", "cannot serialize an empty tensor");
        return false;
    }
    tensor_storage_ptr dense = src->is_contiguous()
                                   ? src
                                   : tensor_contiguous_copy(src, error);
    if (!dense)
        return false;
    const std::size_t payload = dense->count() * dense->itemsize();
    std::string buffer;
    buffer.reserve(24 + src->rank() * 8 + payload);
    static const char magic[4] = {'S', 'K', 'T', 'N'};
    buffer.append(magic, 4);
    append_le<std::uint32_t>(&buffer, 1);
    append_le<std::uint32_t>(&buffer,
                             static_cast<std::uint32_t>(src->dtype));
    append_le<std::uint32_t>(&buffer,
                             static_cast<std::uint32_t>(src->rank()));
    for (std::size_t extent : src->shape)
        append_le<std::uint64_t>(&buffer,
                                 static_cast<std::uint64_t>(extent));
    if (payload != 0)
        buffer.append(reinterpret_cast<const char *>(dense->bytes() +
                                                     dense->offset),
                      payload);
    *out = std::move(buffer);
    return true;
}

bool tensor_from_bytes(const std::string &data, tensor_storage_ptr *out,
                       tensor_error *error) {
    if (data.size() < 16 || data.compare(0, 4, "SKTN") != 0) {
        fail(error, "tensor.invalid_value",
             "tensor.from_bytes: invalid container header");
        return false;
    }
    std::size_t pos = 4;
    std::uint32_t version = 0;
    std::uint32_t dtype_value = 0;
    std::uint32_t rank = 0;
    if (!read_le32(data, &pos, &version) ||
        !read_le32(data, &pos, &dtype_value) ||
        !read_le32(data, &pos, &rank)) {
        fail(error, "tensor.invalid_value",
             "tensor.from_bytes: truncated header");
        return false;
    }
    if (version != 1) {
        fail(error, "tensor.unsupported_dtype",
             "tensor.from_bytes: unsupported container version");
        return false;
    }
    if (rank > kMaxTensorRank) {
        fail(error, "tensor.rank",
             "tensor.from_bytes: rank exceeds " +
                 std::to_string(kMaxTensorRank));
        return false;
    }
    const tensor_dtype dtype = static_cast<tensor_dtype>(dtype_value);
    if (tensor_dtype_size(dtype) == 0) {
        fail(error, "tensor.unsupported_dtype",
             "tensor.from_bytes: unsupported dtype");
        return false;
    }
    std::vector<std::size_t> shape;
    shape.reserve(rank);
    for (std::uint32_t i = 0; i < rank; ++i) {
        std::uint64_t extent = 0;
        if (!read_le64(data, &pos, &extent) ||
            extent > std::numeric_limits<std::size_t>::max()) {
            fail(error, "tensor.invalid_value",
                 "tensor.from_bytes: invalid shape entry");
            return false;
        }
        shape.push_back(static_cast<std::size_t>(extent));
    }
    std::size_t count = 0;
    if (!tensor_numel(shape, &count, error))
        return false;
    const std::size_t itemsize = tensor_dtype_size(dtype);
    std::size_t payload = 0;
    if (mul_overflow(count, itemsize, &payload) ||
        payload != data.size() - pos) {
        fail(error, "tensor.invalid_value",
             "tensor.from_bytes: payload size does not match the shape");
        return false;
    }
    tensor_storage_ptr dst = tensor_new_storage(dtype, shape, error);
    if (!dst)
        return false;
    if (payload != 0)
        std::memcpy(dst->bytes(), data.data() + pos, payload);
    *out = std::move(dst);
    return true;
}

bool tensor_to_raw_bytes(const tensor_storage_ptr &src, std::string *out,
                         tensor_error *error) {
    if (!src) {
        fail(error, "tensor.shape", "cannot serialize an empty tensor");
        return false;
    }
    tensor_storage_ptr dense = src->is_contiguous()
                                   ? src
                                   : tensor_contiguous_copy(src, error);
    if (!dense)
        return false;
    const std::size_t payload = dense->count() * dense->itemsize();
    if (!out) {
        fail(error, "tensor.invalid_value", "output byte buffer is required");
        return false;
    }
    if (payload == 0) {
        out->clear();
        return true;
    }
    out->assign(reinterpret_cast<const char *>(dense->bytes() + dense->offset),
                payload);
    return true;
}

bool tensor_from_raw_bytes(const std::string &data,
                           const std::vector<std::size_t> &shape,
                           tensor_dtype dtype, tensor_storage_ptr *out,
                           tensor_error *error) {
    const std::size_t itemsize = tensor_dtype_size(dtype);
    if (itemsize == 0) {
        fail(error, "tensor.unsupported_dtype",
             "tensor.from_raw_bytes: unsupported dtype");
        return false;
    }
    std::size_t count = 0;
    if (!tensor_numel(shape, &count, error))
        return false;
    std::size_t payload = 0;
    if (mul_overflow(count, itemsize, &payload)) {
        fail(error, "tensor.shape",
             "tensor.from_raw_bytes: byte size overflows address space");
        return false;
    }
    if (payload != data.size()) {
        fail(error, "tensor.invalid_value",
             "tensor.from_raw_bytes: byte length does not match shape");
        return false;
    }
    tensor_storage_ptr dst = tensor_new_storage(dtype, shape, error);
    if (!dst)
        return false;
    if (payload != 0)
        std::memcpy(dst->bytes(), data.data(), payload);
    *out = std::move(dst);
    return true;
}

namespace {

bool read_numeric_truth(const tensor_storage &storage, std::size_t flat,
                        bool *out) {
    if (is_integer_dtype(storage.dtype)) {
        std::int64_t value = 0;
        if (!read_int64(storage, flat, &value))
            return false;
        *out = value != 0;
        return true;
    }
    *out = tensor_read_double(storage, flat) != 0.0;
    return true;
}

bool compare_values(const tensor_storage &a, const tensor_storage &b,
                    std::size_t flat, tensor_compare_op op, bool *out) {
    if (is_integer_dtype(a.dtype)) {
        std::int64_t left = 0;
        std::int64_t right = 0;
        if (!read_int64(a, flat, &left) || !read_int64(b, flat, &right))
            return false;
        switch (op) {
            case TENSOR_CMP_EQ: *out = left == right; break;
            case TENSOR_CMP_NE: *out = left != right; break;
            case TENSOR_CMP_LT: *out = left < right; break;
            case TENSOR_CMP_LE: *out = left <= right; break;
            case TENSOR_CMP_GT: *out = left > right; break;
            case TENSOR_CMP_GE: *out = left >= right; break;
        }
        return true;
    }
    const double left = tensor_read_double(a, flat);
    const double right = tensor_read_double(b, flat);
    switch (op) {
        case TENSOR_CMP_EQ: *out = left == right; break;
        case TENSOR_CMP_NE: *out = left != right; break;
        case TENSOR_CMP_LT: *out = left < right; break;
        case TENSOR_CMP_LE: *out = left <= right; break;
        case TENSOR_CMP_GT: *out = left > right; break;
        case TENSOR_CMP_GE: *out = left >= right; break;
    }
    return true;
}

} // namespace

bool tensor_compare(const tensor_storage_ptr &a, const tensor_storage_ptr &b,
                    tensor_compare_op op, tensor_storage_ptr *out,
                    tensor_error *error) {
    if (!a || !b) {
        fail(error, "tensor.shape", "cannot compare an empty tensor");
        return false;
    }
    if (a->dtype != b->dtype) {
        fail(error, "tensor.dtype_mismatch",
             "tensor comparison operands must have the same dtype");
        return false;
    }
    if (a->shape != b->shape) {
        fail(error, "tensor.shape_mismatch",
             "tensor comparison operands must have the same shape");
        return false;
    }
    if (tensor_dtype_is_complex(a->dtype)) {
        fail(error, "tensor.unsupported_dtype",
             "tensor comparison does not support complex dtypes");
        return false;
    }
    tensor_storage_ptr dst = tensor_new_storage(TENSOR_U8, a->shape, error);
    if (!dst)
        return false;
    unsigned char *target = dst->bytes();
    const std::size_t count = a->count();
    for (std::size_t i = 0; i < count; ++i) {
        bool result = false;
        if (!compare_values(*a, *b, i, op, &result)) {
            fail(error, "tensor.index", "invalid tensor element index");
            return false;
        }
        target[i] = result ? 1u : 0u;
    }
    *out = std::move(dst);
    return true;
}

bool tensor_logical_binary(const tensor_storage_ptr &a,
                           const tensor_storage_ptr &b,
                           tensor_logical_binary_op op,
                           tensor_storage_ptr *out, tensor_error *error) {
    if (!a || !b) {
        fail(error, "tensor.shape",
             "cannot apply a logical op to an empty tensor");
        return false;
    }
    if (a->shape != b->shape) {
        fail(error, "tensor.shape_mismatch",
             "tensor logical operands must have the same shape");
        return false;
    }
    if (tensor_dtype_is_complex(a->dtype) ||
        tensor_dtype_is_complex(b->dtype)) {
        fail(error, "tensor.unsupported_dtype",
             "tensor logical ops do not support complex dtypes");
        return false;
    }
    tensor_storage_ptr dst = tensor_new_storage(TENSOR_U8, a->shape, error);
    if (!dst)
        return false;
    unsigned char *target = dst->bytes();
    const std::size_t count = a->count();
    for (std::size_t i = 0; i < count; ++i) {
        bool left = false;
        bool right = false;
        if (!read_numeric_truth(*a, i, &left) ||
            !read_numeric_truth(*b, i, &right)) {
            fail(error, "tensor.index", "invalid tensor element index");
            return false;
        }
        const bool result = op == TENSOR_LOGICAL_AND ? (left && right)
                                                     : (left || right);
        target[i] = result ? 1u : 0u;
    }
    *out = std::move(dst);
    return true;
}

bool tensor_logical_not(const tensor_storage_ptr &src, tensor_storage_ptr *out,
                        tensor_error *error) {
    if (!src) {
        fail(error, "tensor.shape",
             "cannot apply logical_not to an empty tensor");
        return false;
    }
    if (tensor_dtype_is_complex(src->dtype)) {
        fail(error, "tensor.unsupported_dtype",
             "tensor logical ops do not support complex dtypes");
        return false;
    }
    tensor_storage_ptr dst = tensor_new_storage(TENSOR_U8, src->shape, error);
    if (!dst)
        return false;
    unsigned char *target = dst->bytes();
    const std::size_t count = src->count();
    for (std::size_t i = 0; i < count; ++i) {
        bool value = false;
        if (!read_numeric_truth(*src, i, &value)) {
            fail(error, "tensor.index", "invalid tensor element index");
            return false;
        }
        target[i] = value ? 0u : 1u;
    }
    *out = std::move(dst);
    return true;
}

bool tensor_fp_check(const tensor_storage_ptr &src, tensor_fp_check_op op,
                     tensor_storage_ptr *out, tensor_error *error) {
    if (!src) {
        fail(error, "tensor.shape", "cannot classify an empty tensor");
        return false;
    }
    if (tensor_dtype_is_complex(src->dtype)) {
        fail(error, "tensor.unsupported_dtype",
             "tensor floating-point checks do not support complex dtypes");
        return false;
    }
    tensor_storage_ptr dst = tensor_new_storage(TENSOR_U8, src->shape, error);
    if (!dst)
        return false;
    unsigned char *target = dst->bytes();
    const std::size_t count = src->count();
    const bool floating = is_float_dtype(src->dtype);
    for (std::size_t i = 0; i < count; ++i) {
        bool result = false;
        if (floating) {
            const double value = tensor_read_double(*src, i);
            switch (op) {
                case TENSOR_FP_ISNAN: result = std::isnan(value); break;
                case TENSOR_FP_ISINF: result = std::isinf(value); break;
                case TENSOR_FP_ISFINITE: result = std::isfinite(value); break;
            }
        } else {
            switch (op) {
                case TENSOR_FP_ISNAN:
                case TENSOR_FP_ISINF: result = false; break;
                case TENSOR_FP_ISFINITE: result = true; break;
            }
        }
        target[i] = result ? 1u : 0u;
    }
    *out = std::move(dst);
    return true;
}

void tensor_rng_seed(std::uint64_t seed) { tensor_rng().seed(seed); }

bool tensor_random(const std::vector<std::size_t> &shape, tensor_dtype dtype,
                   bool normal, tensor_storage_ptr *out, tensor_error *error) {
    if (!is_float_dtype(dtype)) {
        fail(error, "tensor.unsupported_dtype",
             "tensor.rand/randn require a floating dtype");
        return false;
    }
    tensor_storage_ptr dst = tensor_new_storage(dtype, shape, error);
    if (!dst)
        return false;
    std::uniform_real_distribution<double> uniform(0.0, 1.0);
    std::normal_distribution<double> gaussian(0.0, 1.0);
    for (std::size_t i = 0; i < dst->count(); ++i) {
        const double value = normal ? gaussian(tensor_rng())
                                    : uniform(tensor_rng());
        if (!tensor_write_double(*dst, i, value, error))
            return false;
    }
    *out = std::move(dst);
    return true;
}

bool tensor_randint(const std::vector<std::size_t> &shape, std::int64_t low,
                    std::int64_t high, tensor_dtype dtype,
                    tensor_storage_ptr *out, tensor_error *error) {
    if (!is_integer_dtype(dtype)) {
        fail(error, "tensor.unsupported_dtype",
             "tensor.randint requires an integer dtype");
        return false;
    }
    if (high <= low) {
        fail(error, "tensor.invalid_value",
             "tensor.randint requires low < high");
        return false;
    }
    tensor_storage_ptr dst = tensor_new_storage(dtype, shape, error);
    if (!dst)
        return false;
    std::uniform_int_distribution<std::int64_t> distribution(low, high - 1);
    for (std::size_t i = 0; i < dst->count(); ++i) {
        if (!tensor_write_int64(*dst, i, distribution(tensor_rng()), error))
            return false;
    }
    *out = std::move(dst);
    return true;
}
