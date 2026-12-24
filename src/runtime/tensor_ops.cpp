#include "tensor.h"
#include "tensor_kernels.h"
#include "tensor_parallel.h"
#include "tensor_simd.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <limits>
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

bool checked_add_i64(std::int64_t a, std::int64_t b, std::int64_t *out) {
#if defined(__GNUC__) || defined(__clang__)
    return !__builtin_add_overflow(a, b, out);
#else
    if ((b > 0 && a > std::numeric_limits<std::int64_t>::max() - b) ||
        (b < 0 && a < std::numeric_limits<std::int64_t>::min() - b))
        return false;
    *out = a + b;
    return true;
#endif
}

bool checked_sub_i64(std::int64_t a, std::int64_t b, std::int64_t *out) {
#if defined(__GNUC__) || defined(__clang__)
    return !__builtin_sub_overflow(a, b, out);
#else
    if ((b < 0 && a > std::numeric_limits<std::int64_t>::max() + b) ||
        (b > 0 && a < std::numeric_limits<std::int64_t>::min() + b))
        return false;
    *out = a - b;
    return true;
#endif
}

bool checked_mul_i64(std::int64_t a, std::int64_t b, std::int64_t *out) {
#if defined(__GNUC__) || defined(__clang__)
    return !__builtin_mul_overflow(a, b, out);
#else
    if (a == 0 || b == 0) {
        *out = 0;
        return true;
    }
    if (a == -1) {
        if (b == std::numeric_limits<std::int64_t>::min())
            return false;
        *out = -b;
        return true;
    }
    if (b == -1) {
        if (a == std::numeric_limits<std::int64_t>::min())
            return false;
        *out = -a;
        return true;
    }
    if (a > 0) {
        if (b > 0) {
            if (a > std::numeric_limits<std::int64_t>::max() / b)
                return false;
        } else if (b < std::numeric_limits<std::int64_t>::min() / a) {
            return false;
        }
    } else {
        if (b > 0) {
            if (a < std::numeric_limits<std::int64_t>::min() / b)
                return false;
        } else if (a != 0 &&
                   b < std::numeric_limits<std::int64_t>::max() / a) {
            return false;
        }
    }
    *out = a * b;
    return true;
#endif
}

bool read_integer(const tensor_storage &storage, std::size_t flat,
                  std::int64_t *out) {
    std::size_t offset = 0;
    if (!storage.flat_byte_offset(flat, &offset))
        return false;
    const unsigned char *p = storage.host_bytes() + offset;
    if (storage.dtype == TENSOR_I8) {
        std::int8_t value = 0;
        std::memcpy(&value, p, sizeof(value));
        *out = value;
        return true;
    }
    if (storage.dtype == TENSOR_U8) {
        std::uint8_t value = 0;
        std::memcpy(&value, p, sizeof(value));
        *out = value;
        return true;
    }
    if (storage.dtype == TENSOR_U16) {
        std::uint16_t value = 0;
        std::memcpy(&value, p, sizeof(value));
        *out = value;
        return true;
    }
    if (storage.dtype == TENSOR_U32) {
        std::uint32_t value = 0;
        std::memcpy(&value, p, sizeof(value));
        *out = value;
        return true;
    }
    if (storage.dtype == TENSOR_I16) {
        std::int16_t value = 0;
        std::memcpy(&value, p, sizeof(value));
        *out = value;
        return true;
    }
    if (storage.dtype == TENSOR_I32) {
        std::int32_t value = 0;
        std::memcpy(&value, p, sizeof(value));
        *out = value;
        return true;
    }
    if (storage.dtype == TENSOR_I64) {
        std::memcpy(out, p, sizeof(*out));
        return true;
    }
    return false;
}


} // namespace

bool tensor_binary_op(const tensor_storage_ptr &a, const tensor_storage_ptr &b,
                      tensor_binary_kind op, tensor_storage_ptr *out,
                      tensor_error *error) {
    if (!a || !b) {
        fail(error, "tensor.shape", "cannot operate on an empty tensor");
        return false;
    }
    if (a->dtype != b->dtype) {
        fail(error, "tensor.dtype_mismatch",
             "tensor operands must have the same dtype");
        return false;
    }
    if (a->shape != b->shape) {
        fail(error, "tensor.shape_mismatch",
             "tensor operands must have the same shape");
        return false;
    }
    if (op == TENSOR_DIV && is_integer_dtype(a->dtype)) {
        fail(error, "tensor.unsupported_dtype",
             "tensor.div requires real or complex floating dtypes");
        return false;
    }
    tensor_storage_ptr dst = tensor_new_storage(a->dtype, a->shape, error);
    if (!dst)
        return false;
    const std::size_t count = a->count();
    if (tensor_dtype_is_complex(a->dtype)) {
        if (a->is_contiguous() && b->is_contiguous()) {
            if (a->dtype == TENSOR_C64) {
                const float *left = reinterpret_cast<const float *>(
                    a->host_bytes() + a->offset);
                const float *right = reinterpret_cast<const float *>(
                    b->host_bytes() + b->offset);
                float *target = reinterpret_cast<float *>(dst->host_bytes());
                switch (op) {
                    case TENSOR_ADD:
                        tensor_simd_add_c64(left, right, target, count);
                        break;
                    case TENSOR_SUB:
                        tensor_simd_sub_c64(left, right, target, count);
                        break;
                    case TENSOR_MUL:
                        tensor_simd_mul_c64(left, right, target, count);
                        break;
                    case TENSOR_DIV:
                        tensor_simd_div_c64(left, right, target, count);
                        break;
                }
            } else {
                const double *left = reinterpret_cast<const double *>(
                    a->host_bytes() + a->offset);
                const double *right = reinterpret_cast<const double *>(
                    b->host_bytes() + b->offset);
                double *target = reinterpret_cast<double *>(dst->host_bytes());
                switch (op) {
                    case TENSOR_ADD:
                        tensor_simd_add_c128(left, right, target, count);
                        break;
                    case TENSOR_SUB:
                        tensor_simd_sub_c128(left, right, target, count);
                        break;
                    case TENSOR_MUL:
                        tensor_simd_mul_c128(left, right, target, count);
                        break;
                    case TENSOR_DIV:
                        tensor_simd_div_c128(left, right, target, count);
                        break;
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
            double rr = 0.0, ri = 0.0;
            switch (op) {
                case TENSOR_ADD: rr = ar + br; ri = ai + bi; break;
                case TENSOR_SUB: rr = ar - br; ri = ai - bi; break;
                case TENSOR_MUL:
                    rr = ar * br - ai * bi;
                    ri = ar * bi + ai * br;
                    break;
                case TENSOR_DIV: {
                    const double denom = br * br + bi * bi;
                    if (denom == 0.0) {
                        fail(error, "tensor.invalid_value",
                             "complex division by zero");
                        return false;
                    }
                    rr = (ar * br + ai * bi) / denom;
                    ri = (ai * br - ar * bi) / denom;
                    break;
                }
            }
            if (!tensor_write_pair(*dst, i, rr, ri, error))
                return false;
        }
        *out = std::move(dst);
        return true;
    }
    if (is_integer_dtype(a->dtype)) {
        if ((a->dtype == TENSOR_I8 || a->dtype == TENSOR_U8) &&
            a->is_contiguous() && b->is_contiguous()) {
            bool ok = false;
            if (a->dtype == TENSOR_I8) {
                ok = tensor_simd_binary_i8(
                    reinterpret_cast<const std::int8_t *>(
                        a->host_bytes() + a->offset),
                    reinterpret_cast<const std::int8_t *>(
                        b->host_bytes() + b->offset),
                    reinterpret_cast<std::int8_t *>(dst->host_bytes()), count,
                    static_cast<int>(op));
            } else {
                ok = tensor_simd_binary_u8(
                    reinterpret_cast<const std::uint8_t *>(
                        a->host_bytes() + a->offset),
                    reinterpret_cast<const std::uint8_t *>(
                        b->host_bytes() + b->offset),
                    reinterpret_cast<std::uint8_t *>(dst->host_bytes()), count,
                    static_cast<int>(op));
            }
            if (!ok) {
                fail(error, "tensor.overflow", "integer tensor overflow");
                return false;
            }
            *out = std::move(dst);
            return true;
        }
        for (std::size_t i = 0; i < count; ++i) {
            std::int64_t left = 0;
            std::int64_t right = 0;
            std::int64_t result = 0;
            if (!read_integer(*a, i, &left) ||
                !read_integer(*b, i, &right)) {
                fail(error, "tensor.index", "invalid tensor element index");
                return false;
            }
            bool ok = true;
            switch (op) {
                case TENSOR_ADD:
                    ok = checked_add_i64(left, right, &result);
                    break;
                case TENSOR_SUB:
                    ok = checked_sub_i64(left, right, &result);
                    break;
                case TENSOR_MUL:
                    ok = checked_mul_i64(left, right, &result);
                    break;
                case TENSOR_DIV:
                    ok = false;
                    break;
            }
            if (!ok) {
                fail(error, "tensor.overflow", "integer tensor overflow");
                return false;
            }
            if (!tensor_write_int64(*dst, i, result, error))
                return false;
        }
        *out = std::move(dst);
        return true;
    }

    if (a->is_contiguous() && b->is_contiguous()) {
        if (a->dtype == TENSOR_F16) {
            tensor_simd_binary_f16(
                reinterpret_cast<const std::uint16_t *>(
                    a->host_bytes() + a->offset),
                reinterpret_cast<const std::uint16_t *>(
                    b->host_bytes() + b->offset),
                reinterpret_cast<std::uint16_t *>(dst->host_bytes()), count,
                (int)op);
        } else if (a->dtype == TENSOR_BF16) {
            tensor_simd_binary_bf16(
                reinterpret_cast<const std::uint16_t *>(
                    a->host_bytes() + a->offset),
                reinterpret_cast<const std::uint16_t *>(
                    b->host_bytes() + b->offset),
                reinterpret_cast<std::uint16_t *>(dst->host_bytes()), count,
                (int)op);
        } else if (a->dtype == TENSOR_F32) {
            const float *left = reinterpret_cast<const float *>(
                a->host_bytes() + a->offset);
            const float *right = reinterpret_cast<const float *>(
                b->host_bytes() + b->offset);
            float *target = reinterpret_cast<float *>(dst->host_bytes());
            if (tensor_simd_avx2_enabled()) {
                switch (op) {
                    case TENSOR_ADD: tensor_simd_add_f32(left, right, target, count); break;
                    case TENSOR_SUB: tensor_simd_sub_f32(left, right, target, count); break;
                    case TENSOR_MUL: tensor_simd_mul_f32(left, right, target, count); break;
                    case TENSOR_DIV: tensor_simd_div_f32(left, right, target, count); break;
                }
            } else {
                tensor_kernel_binary_f32(left, right, target, count, op);
            }
        } else {
            const double *left = reinterpret_cast<const double *>(
                a->host_bytes() + a->offset);
            const double *right = reinterpret_cast<const double *>(
                b->host_bytes() + b->offset);
            double *target = reinterpret_cast<double *>(dst->host_bytes());
            if (tensor_simd_avx2_enabled()) {
                switch (op) {
                    case TENSOR_ADD: tensor_simd_add_f64(left, right, target, count); break;
                    case TENSOR_SUB: tensor_simd_sub_f64(left, right, target, count); break;
                    case TENSOR_MUL: tensor_simd_mul_f64(left, right, target, count); break;
                    case TENSOR_DIV: tensor_simd_div_f64(left, right, target, count); break;
                }
            } else {
                tensor_kernel_binary_f64(left, right, target, count, op);
            }
        }
        *out = std::move(dst);
        return true;
    }

    for (std::size_t i = 0; i < count; ++i) {
        double left = tensor_read_double(*a, i);
        double right = tensor_read_double(*b, i);
        if (a->dtype == TENSOR_F32) {
            float x = (float)left;
            float y = (float)right;
            float result = 0.0f;
            switch (op) {
                case TENSOR_ADD: result = x + y; break;
                case TENSOR_SUB: result = x - y; break;
                case TENSOR_MUL: result = x * y; break;
                case TENSOR_DIV: result = x / y; break;
            }
            if (!tensor_write_double(*dst, i, (double)result, error))
                return false;
        } else {
            double result = 0.0;
            switch (op) {
                case TENSOR_ADD: result = left + right; break;
                case TENSOR_SUB: result = left - right; break;
                case TENSOR_MUL: result = left * right; break;
                case TENSOR_DIV: result = left / right; break;
            }
            if (!tensor_write_double(*dst, i, result, error))
                return false;
        }
    }
    *out = std::move(dst);
    return true;
}

bool tensor_scale(const tensor_storage_ptr &a, double factor,
                  bool factor_is_int, std::int64_t int_factor,
                  tensor_storage_ptr *out, tensor_error *error) {
    if (!a) {
        fail(error, "tensor.shape", "cannot scale an empty tensor");
        return false;
    }
    tensor_storage_ptr dst = tensor_new_storage(a->dtype, a->shape, error);
    if (!dst)
        return false;
    const std::size_t count = a->count();
    if (is_integer_dtype(a->dtype)) {
        if (!factor_is_int) {
            fail(error, "tensor.dtype_mismatch",
                 "integer tensor scale requires an integer factor");
            return false;
        }
        if ((a->dtype == TENSOR_I8 || a->dtype == TENSOR_U8) &&
            a->is_contiguous()) {
            const unsigned char *source = a->host_bytes() + a->offset;
            bool ok = false;
            if (a->dtype == TENSOR_I8) {
                ok = tensor_simd_scale_i8(
                    reinterpret_cast<const std::int8_t *>(source),
                    reinterpret_cast<std::int8_t *>(dst->host_bytes()), count,
                    int_factor);
            } else {
                ok = tensor_simd_scale_u8(
                    reinterpret_cast<const std::uint8_t *>(source),
                    reinterpret_cast<std::uint8_t *>(dst->host_bytes()), count,
                    int_factor);
            }
            if (!ok) {
                fail(error, "tensor.overflow", "integer tensor overflow");
                return false;
            }
            *out = std::move(dst);
            return true;
        }
        for (std::size_t i = 0; i < count; ++i) {
            std::int64_t value = 0;
            std::int64_t result = 0;
            if (!read_integer(*a, i, &value)) {
                fail(error, "tensor.index", "invalid tensor element index");
                return false;
            }
            if (!checked_mul_i64(value, int_factor, &result)) {
                fail(error, "tensor.overflow", "integer tensor overflow");
                return false;
            }
            if (!tensor_write_int64(*dst, i, result, error))
                return false;
        }
        *out = std::move(dst);
        return true;
    }

    if (tensor_dtype_is_complex(a->dtype)) {
        if (a->is_contiguous()) {
            if (a->dtype == TENSOR_C64) {
                const float *source = reinterpret_cast<const float *>(
                    a->host_bytes() + a->offset);
                float *target = reinterpret_cast<float *>(dst->host_bytes());
                tensor_simd_scale_c64(source, (float)factor, target, count);
            } else {
                const double *source = reinterpret_cast<const double *>(
                    a->host_bytes() + a->offset);
                double *target = reinterpret_cast<double *>(dst->host_bytes());
                tensor_simd_scale_c128(source, factor, target, count);
            }
            *out = std::move(dst);
            return true;
        }
        for (std::size_t i = 0; i < count; ++i) {
            double re = 0.0, im = 0.0;
            if (!tensor_read_pair(*a, i, &re, &im)) {
                fail(error, "tensor.index", "invalid tensor element index");
                return false;
            }
            if (!tensor_write_pair(*dst, i, re * factor, im * factor, error))
                return false;
        }
        *out = std::move(dst);
        return true;
    }

    if (a->is_contiguous()) {
        if (a->dtype == TENSOR_F16) {
            tensor_simd_scale_f16(
                reinterpret_cast<const std::uint16_t *>(
                    a->host_bytes() + a->offset),
                (float)factor,
                reinterpret_cast<std::uint16_t *>(dst->host_bytes()), count);
            *out = std::move(dst);
            return true;
        }
        if (a->dtype == TENSOR_BF16) {
            tensor_simd_scale_bf16(
                reinterpret_cast<const std::uint16_t *>(
                    a->host_bytes() + a->offset),
                (float)factor,
                reinterpret_cast<std::uint16_t *>(dst->host_bytes()), count);
            *out = std::move(dst);
            return true;
        }
        if (a->dtype == TENSOR_F32) {
            const float *source = reinterpret_cast<const float *>(
                a->host_bytes() + a->offset);
            float *target = reinterpret_cast<float *>(dst->host_bytes());
            const float narrow = (float)factor;
            if (tensor_simd_avx2_enabled())
                tensor_simd_scale_f32(source, narrow, target, count);
            else
                tensor_kernel_scale_f32(source, narrow, target, count);
        } else {
            const double *source = reinterpret_cast<const double *>(
                a->host_bytes() + a->offset);
            double *target = reinterpret_cast<double *>(dst->host_bytes());
            if (tensor_simd_avx2_enabled())
                tensor_simd_scale_f64(source, factor, target, count);
            else
                tensor_kernel_scale_f64(source, factor, target, count);
        }
        *out = std::move(dst);
        return true;
    }

    if (a->dtype == TENSOR_F32) {
        const float narrow = (float)factor;
        for (std::size_t i = 0; i < count; ++i) {
            float value = (float)tensor_read_double(*a, i);
            if (!tensor_write_double(*dst, i, (double)(value * narrow), error))
                return false;
        }
    } else {
        for (std::size_t i = 0; i < count; ++i) {
            double value = tensor_read_double(*a, i);
            if (!tensor_write_double(*dst, i, value * factor, error))
                return false;
        }
    }
    *out = std::move(dst);
    return true;
}

bool tensor_neg(const tensor_storage_ptr &a, tensor_storage_ptr *out,
                tensor_error *error) {
    if (a && is_integer_dtype(a->dtype))
        return tensor_scale(a, -1.0, true, -1, out, error);
    return tensor_scale(a, -1.0, false, 0, out, error);
}

bool tensor_fill_in_place(tensor_storage_ptr &a, double value,
                         bool value_is_int, std::int64_t int_value,
                         tensor_error *error) {
    if (!a) {
        fail(error, "tensor.shape", "cannot fill an empty tensor");
        return false;
    }
    /* At a method call the receiver and the argument hold one storage ref
     * each; anything above that is a real alias.  Views share `data`. */
    const bool writable =
        a.use_count() <= 2 && a->buffer && a->buffer.use_count() == 1 &&
        a->buffer->writable() &&
        a->is_contiguous() && a->offset == 0;
    tensor_storage_ptr target = a;
    if (!writable) {
        target = tensor_new_storage(a->dtype, a->shape, error);
        if (!target)
            return false;
    }
    const std::size_t count = target->count();
    const bool complex = tensor_dtype_is_complex(target->dtype);
    const bool integer = is_integer_dtype(target->dtype);
    if (complex) {
        if (target->dtype == TENSOR_C64) {
            float *p = reinterpret_cast<float *>(target->host_bytes());
            for (std::size_t i = 0; i < count; ++i) {
                p[2 * i] = (float)value;
                p[2 * i + 1] = 0.0f;
            }
        } else {
            double *p = reinterpret_cast<double *>(target->host_bytes());
            for (std::size_t i = 0; i < count; ++i) {
                p[2 * i] = value;
                p[2 * i + 1] = 0.0;
            }
        }
        if (!writable)
            a = std::move(target);
        return true;
    }
    for (std::size_t i = 0; i < count; ++i) {
        bool ok = false;
        if (complex)
            ok = tensor_write_pair(*target, i, value, 0.0, error);
        else if (value_is_int && integer)
            ok = tensor_write_int64(*target, i, int_value, error);
        else
            ok = tensor_write_double(*target, i, value, error);
        if (!ok)
            return false;
    }
    if (!writable)
        a = std::move(target);
    return true;
}

static bool tensor_binary_assign_impl(
    tensor_storage_ptr &a, const tensor_storage_ptr &b,
    tensor_binary_kind op, tensor_error *error) {
    if (!a || !b) {
        fail(error, "tensor.shape", "cannot add an empty tensor");
        return false;
    }
    if (a->dtype != b->dtype) {
        fail(error, "tensor.dtype_mismatch",
             "tensor operands must have the same dtype");
        return false;
    }
    if (a->shape != b->shape) {
        fail(error, "tensor.shape_mismatch",
             "tensor operands must have the same shape");
        return false;
    }
    const bool writable =
        a.use_count() <= 2 && a->buffer && a->buffer.use_count() == 1 &&
        a->buffer->writable() &&
        a->is_contiguous() && a->offset == 0;
    if (!writable) {
        tensor_storage_ptr out;
        if (!tensor_binary_op(a, b, op, &out, error))
            return false;
        a = std::move(out);
        return true;
    }
    const std::size_t count = a->count();
    if (is_integer_dtype(a->dtype)) {
        for (std::size_t i = 0; i < count; ++i) {
            std::int64_t left = 0;
            std::int64_t right = 0;
            std::int64_t result = 0;
            if (!read_integer(*a, i, &left) ||
                !read_integer(*b, i, &right)) {
                fail(error, "tensor.index", "invalid tensor element index");
                return false;
            }
            const bool ok =
                op == TENSOR_ADD
                    ? checked_add_i64(left, right, &result)
                    : op == TENSOR_SUB
                          ? checked_sub_i64(left, right, &result)
                          : checked_mul_i64(left, right, &result);
            if (!ok) {
                fail(error, "tensor.overflow", "integer tensor overflow");
                return false;
            }
            if (!tensor_write_int64(*a, i, result, error))
                return false;
        }
        return true;
    }
    if (tensor_dtype_is_complex(a->dtype)) {
        if (b->is_contiguous()) {
            if (a->dtype == TENSOR_C64) {
                const float *left = reinterpret_cast<const float *>(
                    a->host_bytes());
                const float *right = reinterpret_cast<const float *>(
                    b->host_bytes() + b->offset);
                float *target = reinterpret_cast<float *>(a->host_bytes());
                if (op == TENSOR_ADD)
                    tensor_simd_add_c64(left, right, target, count);
                else if (op == TENSOR_SUB)
                    tensor_simd_sub_c64(left, right, target, count);
                else
                    tensor_simd_mul_c64(left, right, target, count);
            } else {
                const double *left = reinterpret_cast<const double *>(
                    a->host_bytes());
                const double *right = reinterpret_cast<const double *>(
                    b->host_bytes() + b->offset);
                double *target = reinterpret_cast<double *>(a->host_bytes());
                if (op == TENSOR_ADD)
                    tensor_simd_add_c128(left, right, target, count);
                else if (op == TENSOR_SUB)
                    tensor_simd_sub_c128(left, right, target, count);
                else
                    tensor_simd_mul_c128(left, right, target, count);
            }
            return true;
        }
        for (std::size_t i = 0; i < count; ++i) {
            double ar = 0.0, ai = 0.0, br = 0.0, bi = 0.0;
            if (!tensor_read_pair(*a, i, &ar, &ai) ||
                !tensor_read_pair(*b, i, &br, &bi)) {
                fail(error, "tensor.index", "invalid tensor element index");
                return false;
            }
            double rr = 0.0;
            double ri = 0.0;
            if (op == TENSOR_ADD) {
                rr = ar + br;
                ri = ai + bi;
            } else if (op == TENSOR_SUB) {
                rr = ar - br;
                ri = ai - bi;
            } else {
                rr = ar * br - ai * bi;
                ri = ar * bi + ai * br;
            }
            if (!tensor_write_pair(*a, i, rr, ri, error))
                return false;
        }
        return true;
    }
    if (a->dtype == TENSOR_F16) {
        tensor_simd_binary_f16(
            reinterpret_cast<const std::uint16_t *>(a->host_bytes()),
            reinterpret_cast<const std::uint16_t *>(b->host_bytes()),
            reinterpret_cast<std::uint16_t *>(a->host_bytes()), count, (int)op);
        return true;
    }
    if (a->dtype == TENSOR_BF16) {
        tensor_simd_binary_bf16(
            reinterpret_cast<const std::uint16_t *>(a->host_bytes()),
            reinterpret_cast<const std::uint16_t *>(b->host_bytes()),
            reinterpret_cast<std::uint16_t *>(a->host_bytes()), count, (int)op);
        return true;
    }
    if (a->dtype == TENSOR_F32) {
        const float *left = reinterpret_cast<const float *>(a->host_bytes());
        const float *right = reinterpret_cast<const float *>(b->host_bytes());
        float *target = reinterpret_cast<float *>(a->host_bytes());
        if (tensor_simd_avx2_enabled()) {
            switch (op) {
                case TENSOR_ADD: tensor_simd_add_f32(left, right, target, count); break;
                case TENSOR_SUB: tensor_simd_sub_f32(left, right, target, count); break;
                case TENSOR_MUL: tensor_simd_mul_f32(left, right, target, count); break;
                default: break;
            }
        } else {
            tensor_kernel_binary_f32(left, right, target, count, op);
        }
        return true;
    }
    const double *left = reinterpret_cast<const double *>(a->host_bytes());
    const double *right = reinterpret_cast<const double *>(b->host_bytes());
    double *target = reinterpret_cast<double *>(a->host_bytes());
    if (tensor_simd_avx2_enabled()) {
        switch (op) {
            case TENSOR_ADD: tensor_simd_add_f64(left, right, target, count); break;
            case TENSOR_SUB: tensor_simd_sub_f64(left, right, target, count); break;
            case TENSOR_MUL: tensor_simd_mul_f64(left, right, target, count); break;
            default: break;
        }
    } else {
        tensor_kernel_binary_f64(left, right, target, count, op);
    }
    return true;
}

bool tensor_add_assign(tensor_storage_ptr &a, const tensor_storage_ptr &b,
                       tensor_error *error) {
    return tensor_binary_assign_impl(a, b, TENSOR_ADD, error);
}

bool tensor_sub_assign(tensor_storage_ptr &a, const tensor_storage_ptr &b,
                       tensor_error *error) {
    return tensor_binary_assign_impl(a, b, TENSOR_SUB, error);
}

bool tensor_mul_assign(tensor_storage_ptr &a, const tensor_storage_ptr &b,
                       tensor_error *error) {
    return tensor_binary_assign_impl(a, b, TENSOR_MUL, error);
}

bool tensor_copy_from(tensor_storage_ptr &a, const tensor_storage_ptr &b,
                      tensor_error *error) {
    if (!a || !b) {
        fail(error, "tensor.shape", "cannot copy into an empty tensor");
        return false;
    }
    if (a->shape != b->shape) {
        fail(error, "tensor.shape_mismatch",
             "copy_assign requires matching shapes");
        return false;
    }
    tensor_storage_ptr source = b;
    if (source->dtype != a->dtype) {
        source = tensor_astype_copy(b, a->dtype, error);
        if (!source)
            return false;
    }
    const bool writable =
        a.use_count() <= 2 && a->buffer && a->buffer.use_count() == 1 &&
        a->buffer->writable() &&
        a->is_contiguous() && a->offset == 0;
    if (!writable) {
        a = std::move(source);
        return true;
    }
    const std::size_t count = a->count();
    const std::size_t itemsize = a->itemsize();
    for (std::size_t i = 0; i < count; ++i) {
        std::size_t source_offset = 0;
        std::size_t target_offset = 0;
        if (!source->flat_byte_offset(i, &source_offset) ||
            !a->flat_byte_offset(i, &target_offset)) {
            fail(error, "tensor.index", "invalid tensor element index");
            return false;
        }
        std::memcpy(a->host_bytes() + target_offset,
                    source->host_bytes() + source_offset, itemsize);
    }
    return true;
}

bool tensor_div_assign(tensor_storage_ptr &a, const tensor_storage_ptr &b,
                       tensor_error *error) {
    if (!a || !b) {
        fail(error, "tensor.shape", "cannot divide an empty tensor");
        return false;
    }
    if (a->dtype != b->dtype) {
        fail(error, "tensor.dtype_mismatch",
             "tensor operands must have the same dtype");
        return false;
    }
    if (a->shape != b->shape) {
        fail(error, "tensor.shape_mismatch",
             "tensor operands must have the same shape");
        return false;
    }
    if (is_integer_dtype(a->dtype)) {
        fail(error, "tensor.unsupported_dtype",
             "tensor.div requires real or complex floating dtypes");
        return false;
    }
    const bool writable =
        a.use_count() <= 2 && a->buffer && a->buffer.use_count() == 1 &&
        a->buffer->writable() &&
        a->is_contiguous() && a->offset == 0;
    if (!writable) {
        tensor_storage_ptr out;
        if (!tensor_binary_op(a, b, TENSOR_DIV, &out, error))
            return false;
        a = std::move(out);
        return true;
    }
    const std::size_t count = a->count();
    if (tensor_dtype_is_complex(a->dtype)) {
        if (b->is_contiguous()) {
            if (a->dtype == TENSOR_C64) {
                float *left = reinterpret_cast<float *>(a->host_bytes());
                const float *right = reinterpret_cast<const float *>(
                    b->host_bytes() + b->offset);
                if (tensor_simd_any_zero_denom_c64(right, count)) {
                    fail(error, "tensor.invalid_value",
                         "complex division by zero");
                    return false;
                }
                tensor_simd_div_c64(left, right, left, count);
            } else {
                double *left = reinterpret_cast<double *>(a->host_bytes());
                const double *right = reinterpret_cast<const double *>(
                    b->host_bytes() + b->offset);
                if (tensor_simd_any_zero_denom_c128(right, count)) {
                    fail(error, "tensor.invalid_value",
                         "complex division by zero");
                    return false;
                }
                tensor_simd_div_c128(left, right, left, count);
            }
            return true;
        }
        for (std::size_t i = 0; i < count; ++i) {
            double ar = 0.0, ai = 0.0, br = 0.0, bi = 0.0;
            if (!tensor_read_pair(*a, i, &ar, &ai) ||
                !tensor_read_pair(*b, i, &br, &bi)) {
                fail(error, "tensor.index", "invalid tensor element index");
                return false;
            }
            const double denom = br * br + bi * bi;
            if (denom == 0.0) {
                fail(error, "tensor.invalid_value",
                     "complex division by zero");
                return false;
            }
            if (!tensor_write_pair(*a, i, (ar * br + ai * bi) / denom,
                                   (ai * br - ar * bi) / denom, error))
                return false;
        }
        return true;
    }
    if (a->dtype == TENSOR_F16) {
        tensor_simd_binary_f16(
            reinterpret_cast<const std::uint16_t *>(a->host_bytes()),
            reinterpret_cast<const std::uint16_t *>(b->host_bytes()),
            reinterpret_cast<std::uint16_t *>(a->host_bytes()), count,
            (int)TENSOR_DIV);
        return true;
    }
    if (a->dtype == TENSOR_BF16) {
        tensor_simd_binary_bf16(
            reinterpret_cast<const std::uint16_t *>(a->host_bytes()),
            reinterpret_cast<const std::uint16_t *>(b->host_bytes()),
            reinterpret_cast<std::uint16_t *>(a->host_bytes()), count,
            (int)TENSOR_DIV);
        return true;
    }
    if (a->dtype == TENSOR_F32) {
        const float *left = reinterpret_cast<const float *>(a->host_bytes());
        const float *right = reinterpret_cast<const float *>(b->host_bytes());
        float *target = reinterpret_cast<float *>(a->host_bytes());
        if (tensor_simd_avx2_enabled())
            tensor_simd_div_f32(left, right, target, count);
        else
            tensor_kernel_binary_f32(left, right, target, count, TENSOR_DIV);
        return true;
    }
    {
        const double *left = reinterpret_cast<const double *>(a->host_bytes());
        const double *right = reinterpret_cast<const double *>(b->host_bytes());
        double *target = reinterpret_cast<double *>(a->host_bytes());
        if (tensor_simd_avx2_enabled())
            tensor_simd_div_f64(left, right, target, count);
        else
            tensor_kernel_binary_f64(left, right, target, count, TENSOR_DIV);
        return true;
    }
}

bool tensor_abs_assign(tensor_storage_ptr &a, tensor_error *error) {
    if (!a) {
        fail(error, "tensor.shape", "cannot abs an empty tensor");
        return false;
    }
    const bool writable =
        a.use_count() <= 2 && a->buffer && a->buffer.use_count() == 1 &&
        a->buffer->writable() &&
        a->is_contiguous() && a->offset == 0;
    if (!writable || tensor_dtype_is_complex(a->dtype)) {
        tensor_storage_ptr out;
        if (!tensor_unary(a, TENSOR_UNARY_ABS, &out, error))
            return false;
        a = std::move(out);
        return true;
    }
    const std::size_t count = a->count();
    if (is_integer_dtype(a->dtype)) {
        for (std::size_t i = 0; i < count; ++i) {
            std::int64_t value = 0;
            if (!read_integer(*a, i, &value)) {
                fail(error, "tensor.index", "invalid tensor element index");
                return false;
            }
            if (value == std::numeric_limits<std::int64_t>::min()) {
                fail(error, "tensor.overflow", "integer tensor overflow");
                return false;
            }
            if (!tensor_write_int64(*a, i, value < 0 ? -value : value,
                                    error))
                return false;
        }
        return true;
    }
    if (a->dtype == TENSOR_F32) {
        float *target = reinterpret_cast<float *>(a->host_bytes());
        for (std::size_t i = 0; i < count; ++i)
            target[i] = std::fabs(target[i]);
        return true;
    }
    if (a->dtype == TENSOR_F64) {
        double *target = reinterpret_cast<double *>(a->host_bytes());
        for (std::size_t i = 0; i < count; ++i)
            target[i] = std::fabs(target[i]);
        return true;
    }
    for (std::size_t i = 0; i < count; ++i) {
        const double value = tensor_read_double(*a, i);
        if (!tensor_write_double(*a, i, std::fabs(value), error))
            return false;
    }
    return true;
}

bool tensor_clamp_assign(tensor_storage_ptr &a, bool has_min, double min_value,
                         bool has_max, double max_value,
                         tensor_error *error) {
    if (!a) {
        fail(error, "tensor.shape", "cannot clamp an empty tensor");
        return false;
    }
    tensor_storage_ptr out;
    if (!tensor_clamp(a, has_min, min_value, has_max, max_value, &out, error))
        return false;
    const bool writable =
        a.use_count() <= 2 && a->buffer && a->buffer.use_count() == 1 &&
        a->buffer->writable() &&
        a->is_contiguous() && a->offset == 0;
    if (!writable) {
        a = std::move(out);
        return true;
    }
    std::memcpy(a->host_bytes(), out->host_bytes(), a->nbytes);
    return true;
}

bool tensor_scale_assign(tensor_storage_ptr &a, double factor,
                         bool factor_is_int, std::int64_t int_factor,
                         tensor_error *error) {
    if (!a) {
        fail(error, "tensor.shape", "cannot scale an empty tensor");
        return false;
    }
    const bool writable =
        a.use_count() <= 2 && a->buffer && a->buffer.use_count() == 1 &&
        a->buffer->writable() &&
        a->is_contiguous() && a->offset == 0;
    if (!writable) {
        tensor_storage_ptr out;
        if (!tensor_scale(a, factor, factor_is_int, int_factor, &out, error))
            return false;
        a = std::move(out);
        return true;
    }
    const std::size_t count = a->count();
    if (is_integer_dtype(a->dtype)) {
        if (!factor_is_int) {
            fail(error, "tensor.dtype_mismatch",
                 "integer tensor scale requires an integer factor");
            return false;
        }
        for (std::size_t i = 0; i < count; ++i) {
            std::int64_t value = 0;
            std::int64_t result = 0;
            if (!read_integer(*a, i, &value)) {
                fail(error, "tensor.index", "invalid tensor element index");
                return false;
            }
            if (!checked_mul_i64(value, int_factor, &result)) {
                fail(error, "tensor.overflow", "integer tensor overflow");
                return false;
            }
            if (!tensor_write_int64(*a, i, result, error))
                return false;
        }
        return true;
    }
    if (tensor_dtype_is_complex(a->dtype)) {
        if (a->dtype == TENSOR_C64) {
            float *target = reinterpret_cast<float *>(a->host_bytes());
            tensor_simd_scale_c64(target, (float)factor, target, count);
        } else {
            double *target = reinterpret_cast<double *>(a->host_bytes());
            tensor_simd_scale_c128(target, factor, target, count);
        }
        return true;
    }
    if (a->dtype == TENSOR_F16) {
        tensor_simd_scale_f16(
            reinterpret_cast<const std::uint16_t *>(a->host_bytes()),
            (float)factor,
            reinterpret_cast<std::uint16_t *>(a->host_bytes()), count);
        return true;
    }
    if (a->dtype == TENSOR_BF16) {
        tensor_simd_scale_bf16(
            reinterpret_cast<const std::uint16_t *>(a->host_bytes()),
            (float)factor,
            reinterpret_cast<std::uint16_t *>(a->host_bytes()), count);
        return true;
    }
    if (a->dtype == TENSOR_F32) {
        const float *source = reinterpret_cast<const float *>(a->host_bytes());
        float *target = reinterpret_cast<float *>(a->host_bytes());
        const float narrow = (float)factor;
        if (tensor_simd_avx2_enabled())
            tensor_simd_scale_f32(source, narrow, target, count);
        else
            tensor_kernel_scale_f32(source, narrow, target, count);
        return true;
    }
    {
        const double *source = reinterpret_cast<const double *>(a->host_bytes());
        double *target = reinterpret_cast<double *>(a->host_bytes());
        if (tensor_simd_avx2_enabled())
            tensor_simd_scale_f64(source, factor, target, count);
        else
            tensor_kernel_scale_f64(source, factor, target, count);
        return true;
    }
}

bool tensor_reduce(const tensor_storage_ptr &a, tensor_reduction_op op,
                   tensor_number *out, tensor_error *error) {
    if (!a) {
        fail(error, "tensor.shape", "cannot reduce an empty tensor");
        return false;
    }
    const std::size_t count = a->count();
    if (tensor_dtype_is_complex(a->dtype)) {
        fail(error, "tensor.unsupported_dtype",
             "complex reductions require an explicit real/imag component");
        return false;
    }
    const bool integer = is_integer_dtype(a->dtype);
    if (count == 0) {
        if (op == TENSOR_SUM) {
            out->is_int = integer;
            if (integer)
                out->integer = 0;
            else
                out->real = 0.0;
            return true;
        }
        fail(error, "tensor.shape", "reduction of an empty tensor has no value");
        return false;
    }

    if (integer) {
        const bool unsigned_dtype =
            a->dtype == TENSOR_U8 || a->dtype == TENSOR_U16 ||
            a->dtype == TENSOR_U32;
        if (unsigned_dtype && a->is_contiguous() &&
            (op == TENSOR_SUM || op == TENSOR_MEAN || op == TENSOR_MIN ||
             op == TENSOR_MAX)) {
            std::uint64_t aggregate = 0;
            const bool want_max = op == TENSOR_MAX;
            if (a->dtype == TENSOR_U8) {
                const std::uint8_t *p = reinterpret_cast<const std::uint8_t *>(
                    a->host_bytes() + a->offset);
                aggregate = (op == TENSOR_SUM || op == TENSOR_MEAN)
                                ? tensor_simd_sum_u8(p, count)
                                : (want_max ? tensor_simd_max_u8(p, count)
                                            : tensor_simd_min_u8(p, count));
            } else if (a->dtype == TENSOR_U16) {
                const std::uint16_t *p =
                    reinterpret_cast<const std::uint16_t *>(
                        a->host_bytes() + a->offset);
                aggregate = (op == TENSOR_SUM || op == TENSOR_MEAN)
                                ? tensor_simd_sum_u16(p, count)
                                : (want_max ? tensor_simd_max_u16(p, count)
                                            : tensor_simd_min_u16(p, count));
            } else {
                const std::uint32_t *p =
                    reinterpret_cast<const std::uint32_t *>(
                        a->host_bytes() + a->offset);
                aggregate = (op == TENSOR_SUM || op == TENSOR_MEAN)
                                ? tensor_simd_sum_u32(p, count)
                                : (want_max ? tensor_simd_max_u32(p, count)
                                            : tensor_simd_min_u32(p, count));
            }
            if (aggregate >
                static_cast<std::uint64_t>(
                    std::numeric_limits<std::int64_t>::max())) {
                fail(error, "tensor.overflow", "integer reduction overflow");
                return false;
            }
            if (op == TENSOR_MEAN) {
                out->is_int = false;
                out->real = static_cast<double>(aggregate) /
                            static_cast<double>(count);
            } else {
                out->is_int = true;
                out->integer = static_cast<std::int64_t>(aggregate);
            }
            return true;
        }
        const bool signed_dtype =
            a->dtype == TENSOR_I8 || a->dtype == TENSOR_I16 ||
            a->dtype == TENSOR_I32;
        if (signed_dtype && a->is_contiguous() &&
            (op == TENSOR_SUM || op == TENSOR_MEAN || op == TENSOR_MIN ||
             op == TENSOR_MAX)) {
            std::int64_t aggregate = 0;
            const bool want_max = op == TENSOR_MAX;
            /* i64 accumulation cannot overflow for addressable tensors. */
            if (a->dtype == TENSOR_I8) {
                const std::int8_t *p = reinterpret_cast<const std::int8_t *>(
                    a->host_bytes() + a->offset);
                aggregate = (op == TENSOR_SUM || op == TENSOR_MEAN)
                                ? tensor_simd_sum_i8(p, count)
                                : (want_max ? tensor_simd_max_i8(p, count)
                                            : tensor_simd_min_i8(p, count));
            } else if (a->dtype == TENSOR_I16) {
                const std::int16_t *p =
                    reinterpret_cast<const std::int16_t *>(
                        a->host_bytes() + a->offset);
                aggregate = (op == TENSOR_SUM || op == TENSOR_MEAN)
                                ? tensor_simd_sum_i16(p, count)
                                : (want_max ? tensor_simd_max_i16(p, count)
                                            : tensor_simd_min_i16(p, count));
            } else {
                const std::int32_t *p =
                    reinterpret_cast<const std::int32_t *>(
                        a->host_bytes() + a->offset);
                aggregate = (op == TENSOR_SUM || op == TENSOR_MEAN)
                                ? tensor_simd_sum_i32(p, count)
                                : (want_max ? tensor_simd_max_i32(p, count)
                                            : tensor_simd_min_i32(p, count));
            }
            if (op == TENSOR_MEAN) {
                out->is_int = false;
                out->real = static_cast<double>(aggregate) /
                            static_cast<double>(count);
            } else {
                out->is_int = true;
                out->integer = aggregate;
            }
            return true;
        }
        std::int64_t first = 0;
        if (!read_integer(*a, 0, &first)) {
            fail(error, "tensor.index", "invalid tensor element index");
            return false;
        }
        if (op == TENSOR_SUM || op == TENSOR_MEAN) {
            std::int64_t sum = 0;
            for (std::size_t i = 0; i < count; ++i) {
                std::int64_t value = 0;
                if (!read_integer(*a, i, &value)) {
                    fail(error, "tensor.index",
                         "invalid tensor element index");
                    return false;
                }
                if (!checked_add_i64(sum, value, &sum)) {
                    fail(error, "tensor.overflow", "integer reduction overflow");
                    return false;
                }
            }
            if (op == TENSOR_MEAN) {
                out->is_int = false;
                out->real = (double)sum / (double)count;
            } else {
                out->is_int = true;
                out->integer = sum;
            }
            return true;
        }
        std::int64_t best = first;
        for (std::size_t i = 1; i < count; ++i) {
            std::int64_t value = 0;
            if (!read_integer(*a, i, &value)) {
                fail(error, "tensor.index", "invalid tensor element index");
                return false;
            }
            if ((op == TENSOR_MIN && value < best) ||
                (op == TENSOR_MAX && value > best))
                best = value;
        }
        out->is_int = true;
        out->integer = best;
        return true;
    }

    const bool simd = tensor_simd_avx2_enabled();
    if (op == TENSOR_SUM || op == TENSOR_MEAN) {
        double sum = 0.0;
        if (a->is_contiguous() &&
            (a->dtype == TENSOR_F32 || a->dtype == TENSOR_F64 ||
             a->dtype == TENSOR_F16 || a->dtype == TENSOR_BF16)) {
            if (a->dtype == TENSOR_F32) {
                const float *source = reinterpret_cast<const float *>(
                    a->host_bytes() + a->offset);
                sum = simd ? tensor_simd_sum_f32(source, count)
                           : tensor_kernel_sum_f32(source, count);
            } else if (a->dtype == TENSOR_F64) {
                const double *source = reinterpret_cast<const double *>(
                    a->host_bytes() + a->offset);
                sum = simd ? tensor_simd_sum_f64(source, count)
                           : tensor_kernel_sum_f64(source, count);
            } else if (a->dtype == TENSOR_F16) {
                sum = tensor_simd_sum_f16(
                    reinterpret_cast<const std::uint16_t *>(
                        a->host_bytes() + a->offset),
                    count);
            } else {
                sum = tensor_simd_sum_bf16(
                    reinterpret_cast<const std::uint16_t *>(
                        a->host_bytes() + a->offset),
                    count);
            }
        } else {
            for (std::size_t i = 0; i < count; ++i)
                sum += tensor_read_double(*a, i);
        }
        out->is_int = false;
        out->real = op == TENSOR_MEAN ? sum / (double)count : sum;
        return true;
    }

    double best = 0.0;
    if (a->is_contiguous() &&
        (a->dtype == TENSOR_F32 || a->dtype == TENSOR_F64 ||
         a->dtype == TENSOR_F16 || a->dtype == TENSOR_BF16)) {
        if (a->dtype == TENSOR_F32) {
            const float *source = reinterpret_cast<const float *>(
                a->host_bytes() + a->offset);
            best = simd
                       ? (op == TENSOR_MIN
                              ? tensor_simd_min_f32(source, count)
                              : tensor_simd_max_f32(source, count))
                       : (op == TENSOR_MIN
                              ? tensor_kernel_min_f32(source, count)
                              : tensor_kernel_max_f32(source, count));
        } else if (a->dtype == TENSOR_F64) {
            const double *source = reinterpret_cast<const double *>(
                a->host_bytes() + a->offset);
            best = simd
                       ? (op == TENSOR_MIN
                              ? tensor_simd_min_f64(source, count)
                              : tensor_simd_max_f64(source, count))
                       : (op == TENSOR_MIN
                              ? tensor_kernel_min_f64(source, count)
                              : tensor_kernel_max_f64(source, count));
        } else if (a->dtype == TENSOR_F16) {
            const std::uint16_t *source =
                reinterpret_cast<const std::uint16_t *>(
                    a->host_bytes() + a->offset);
            best = op == TENSOR_MIN ? tensor_simd_min_f16(source, count)
                                    : tensor_simd_max_f16(source, count);
        } else {
            const std::uint16_t *source =
                reinterpret_cast<const std::uint16_t *>(
                    a->host_bytes() + a->offset);
            best = op == TENSOR_MIN ? tensor_simd_min_bf16(source, count)
                                    : tensor_simd_max_bf16(source, count);
        }
    } else {
        best = tensor_read_double(*a, 0);
        for (std::size_t i = 1; i < count; ++i) {
            double value = tensor_read_double(*a, i);
            best = op == TENSOR_MIN ? std::fmin(best, value)
                                    : std::fmax(best, value);
        }
    }
    out->is_int = false;
    out->real = best;
    return true;
}

bool tensor_mul_add(const tensor_storage_ptr &a, const tensor_storage_ptr &b,
                    const tensor_storage_ptr &c, tensor_storage_ptr *out,
                    tensor_error *error) {
    if (!a || !b || !c) {
        fail(error, "tensor.shape", "cannot combine an empty tensor");
        return false;
    }
    if (a->shape != b->shape || a->shape != c->shape) {
        fail(error, "tensor.shape_mismatch",
             "mul_add operands must have the same shape");
        return false;
    }
    tensor_storage_ptr dst = tensor_new_storage(a->dtype, a->shape, error);
    if (!dst)
        return false;
    const std::size_t count = a->count();
    if (a->is_contiguous() && b->is_contiguous() && c->is_contiguous() &&
        a->dtype == TENSOR_F32) {
        tensor_simd_mul_add_f32(
            reinterpret_cast<const float *>(a->host_bytes() + a->offset),
            reinterpret_cast<const float *>(b->host_bytes() + b->offset),
            reinterpret_cast<const float *>(c->host_bytes() + c->offset),
            reinterpret_cast<float *>(dst->host_bytes()), count);
        *out = std::move(dst);
        return true;
    }
    if (a->is_contiguous() && b->is_contiguous() && c->is_contiguous() &&
        a->dtype == TENSOR_F64) {
        tensor_simd_mul_add_f64(
            reinterpret_cast<const double *>(a->host_bytes() + a->offset),
            reinterpret_cast<const double *>(b->host_bytes() + b->offset),
            reinterpret_cast<const double *>(c->host_bytes() + c->offset),
            reinterpret_cast<double *>(dst->host_bytes()), count);
        *out = std::move(dst);
        return true;
    }
    for (std::size_t i = 0; i < count; ++i) {
        const double value = tensor_read_double(*a, i) *
                                 tensor_read_double(*b, i) +
                             tensor_read_double(*c, i);
        if (!tensor_write_double(*dst, i, value, error))
            return false;
    }
    *out = std::move(dst);
    return true;
}

bool tensor_scale_add(const tensor_storage_ptr &a, double factor,
                      double addend, tensor_storage_ptr *out,
                      tensor_error *error) {
    if (!a) {
        fail(error, "tensor.shape", "cannot scale an empty tensor");
        return false;
    }
    tensor_storage_ptr dst = tensor_new_storage(a->dtype, a->shape, error);
    if (!dst)
        return false;
    const std::size_t count = a->count();
    if (a->is_contiguous() && a->dtype == TENSOR_F32) {
        tensor_simd_scale_add_f32(
            reinterpret_cast<const float *>(a->host_bytes() + a->offset),
            static_cast<float>(factor), static_cast<float>(addend),
            reinterpret_cast<float *>(dst->host_bytes()), count);
        *out = std::move(dst);
        return true;
    }
    if (a->is_contiguous() && a->dtype == TENSOR_F64) {
        tensor_simd_scale_add_f64(
            reinterpret_cast<const double *>(a->host_bytes() + a->offset), factor,
            addend, reinterpret_cast<double *>(dst->host_bytes()), count);
        *out = std::move(dst);
        return true;
    }
    for (std::size_t i = 0; i < count; ++i) {
        const double value =
            tensor_read_double(*a, i) * factor + addend;
        if (!tensor_write_double(*dst, i, value, error))
            return false;
    }
    *out = std::move(dst);
    return true;
}

bool tensor_lerp_assign(tensor_storage_ptr &dst,
                        const tensor_storage_ptr &other, double self_factor,
                        double other_factor, tensor_error *error) {
    if (!dst || !other) {
        fail(error, "tensor.shape", "cannot combine an empty tensor");
        return false;
    }
    if (dst->shape != other->shape) {
        fail(error, "tensor.shape_mismatch",
             "lerp_assign operands must have the same shape");
        return false;
    }
    const std::size_t count = dst->count();
    const bool writable = dst.use_count() <= 2 && dst->buffer &&
                          dst->buffer.use_count() == 1 &&
                          dst->buffer->writable() &&
                          dst->is_contiguous() && dst->offset == 0;
    if (writable && other->is_contiguous() && dst->dtype == TENSOR_F32) {
        tensor_simd_lerp_f32(
            reinterpret_cast<float *>(dst->host_bytes()),
            reinterpret_cast<const float *>(other->host_bytes() + other->offset),
            static_cast<float>(self_factor),
            static_cast<float>(other_factor), count);
        return true;
    }
    if (writable && other->is_contiguous() && dst->dtype == TENSOR_F64) {
        tensor_simd_lerp_f64(
            reinterpret_cast<double *>(dst->host_bytes()),
            reinterpret_cast<const double *>(other->host_bytes() + other->offset),
            self_factor, other_factor, count);
        return true;
    }
    tensor_storage_ptr out = tensor_new_storage(dst->dtype, dst->shape, error);
    if (!out)
        return false;
    /* Shared destination: copy once and run the same fast kernel on the
     * fresh buffer instead of element-wise double round trips. */
    if (dst->is_contiguous() && other->is_contiguous() &&
        (dst->dtype == TENSOR_F32 || dst->dtype == TENSOR_F64)) {
        std::memcpy(out->host_bytes(), dst->host_bytes() + dst->offset, dst->nbytes);
        if (dst->dtype == TENSOR_F32) {
            tensor_simd_lerp_f32(
                reinterpret_cast<float *>(out->host_bytes()),
                reinterpret_cast<const float *>(other->host_bytes() +
                                                other->offset),
                static_cast<float>(self_factor),
                static_cast<float>(other_factor), count);
        } else {
            tensor_simd_lerp_f64(
                reinterpret_cast<double *>(out->host_bytes()),
                reinterpret_cast<const double *>(other->host_bytes() +
                                                 other->offset),
                self_factor, other_factor, count);
        }
        dst = std::move(out);
        return true;
    }
    for (std::size_t i = 0; i < count; ++i) {
        const double value = tensor_read_double(*dst, i) * self_factor +
                             tensor_read_double(*other, i) * other_factor;
        if (!tensor_write_double(*out, i, value, error))
            return false;
    }
    dst = std::move(out);
    return true;
}

bool tensor_matmul_epilogue(const tensor_storage_ptr &a,
                            const tensor_storage_ptr &b,
                            const tensor_storage_ptr &bias, int activation,
                            tensor_storage_ptr *out, tensor_error *error) {
    if (!a || !b) {
        fail(error, "tensor.shape", "cannot multiply an empty tensor");
        return false;
    }
    if (a->rank() != 2 || b->rank() != 2) {
        fail(error, "tensor.rank", "matmul requires rank-2 operands");
        return false;
    }
    if (a->dtype != b->dtype) {
        fail(error, "tensor.dtype_mismatch",
             "matmul operands must have the same dtype");
        return false;
    }
    if (a->shape[1] != b->shape[0]) {
        fail(error, "tensor.shape_mismatch",
             "matmul inner dimensions do not match");
        return false;
    }
    const std::size_t m = a->shape[0];
    const std::size_t k = a->shape[1];
    const std::size_t n = b->shape[1];
    if (bias && (bias->rank() != 1 || bias->shape[0] != n)) {
        fail(error, "tensor.shape_mismatch",
             "matmul_epilogue bias length does not match columns");
        return false;
    }
    tensor_storage_ptr left = a;
    tensor_storage_ptr right = b;
    if (!left->is_contiguous()) {
        left = tensor_contiguous_copy(a, error);
        if (!left)
            return false;
    }
    if (!right->is_contiguous()) {
        right = tensor_contiguous_copy(b, error);
        if (!right)
            return false;
    }
    tensor_storage_ptr bias_storage = bias;
    if (bias_storage && !bias_storage->is_contiguous()) {
        bias_storage = tensor_contiguous_copy(bias, error);
        if (!bias_storage)
            return false;
    }
    tensor_storage_ptr dst = tensor_new_storage(a->dtype, {m, n}, error);
    if (!dst)
        return false;
    if (a->dtype == TENSOR_F32) {
        const float *bias_ptr =
            bias_storage ? reinterpret_cast<const float *>(
                              bias_storage->host_bytes() + bias_storage->offset)
                        : nullptr;
        tensor_simd_matmul_f32_epilogue(
            reinterpret_cast<const float *>(left->host_bytes() + left->offset),
            reinterpret_cast<const float *>(right->host_bytes() + right->offset),
            reinterpret_cast<float *>(dst->host_bytes()), m, k, n, bias_ptr,
            activation);
        *out = std::move(dst);
        return true;
    }
    if (a->dtype == TENSOR_F64) {
        const double *bias_ptr =
            bias_storage ? reinterpret_cast<const double *>(
                              bias_storage->host_bytes() + bias_storage->offset)
                        : nullptr;
        tensor_simd_matmul_f64_epilogue(
            reinterpret_cast<const double *>(left->host_bytes() + left->offset),
            reinterpret_cast<const double *>(right->host_bytes() + right->offset),
            reinterpret_cast<double *>(dst->host_bytes()), m, k, n, bias_ptr,
            activation);
        *out = std::move(dst);
        return true;
    }
    /* Other dtypes: plain matmul, then the epilogue in one pass. */
    if (!tensor_matmul(a, b, &dst, error))
        return false;
    for (std::size_t i = 0; i < m; ++i) {
        for (std::size_t j = 0; j < n; ++j) {
            double value = tensor_read_double(*dst, i * n + j);
            if (bias)
                value += tensor_read_double(*bias, j);
            if (activation == 1 && value < 0.0)
                value = 0.0;
            if (!tensor_write_double(*dst, i * n + j, value, error))
                return false;
        }
    }
    *out = std::move(dst);
    return true;
}

namespace {

/* Per-row normalization: one Welford pass over (x + residual), then one
 * pass writing (v - mean) * scale * weight + bias. */
template <typename T>
void layer_norm_rows(const T *in, T *out, const double *weight,
                     const double *bias, const T *residual, std::size_t rows,
                     std::size_t width, double eps) {
    for (std::size_t row = 0; row < rows; ++row) {
        const std::size_t base = row * width;
        double mean = 0.0;
        double m2 = 0.0;
        for (std::size_t j = 0; j < width; ++j) {
            double value = static_cast<double>(in[base + j]);
            if (residual)
                value += static_cast<double>(residual[base + j]);
            const double delta = value - mean;
            mean += delta / static_cast<double>(j + 1);
            m2 += delta * (value - mean);
        }
        const double variance = width > 0 ? m2 / static_cast<double>(width)
                                          : 0.0;
        const double scale = 1.0 / std::sqrt(variance + eps);
        for (std::size_t j = 0; j < width; ++j) {
            double value = static_cast<double>(in[base + j]);
            if (residual)
                value += static_cast<double>(residual[base + j]);
            double normalized = (value - mean) * scale;
            if (weight)
                normalized *= weight[j];
            if (bias)
                normalized += bias[j];
            out[base + j] = static_cast<T>(normalized);
        }
    }
}

} // namespace

bool tensor_attention_backward(
    const tensor_storage_ptr &query, const tensor_storage_ptr &key,
    const tensor_storage_ptr &value, const tensor_storage_ptr &output,
    const tensor_storage_ptr &grad_output, const tensor_storage_ptr &mask,
    const tensor_storage_ptr &bias, bool has_scale, double scale,
    bool causal, std::int64_t causal_offset,
    tensor_storage_ptr *grad_query, tensor_storage_ptr *grad_key,
    tensor_storage_ptr *grad_value, tensor_error *error) {
    if (!query || !key || !value || !output || !grad_output) {
        fail(error, "tensor.shape",
             "attention_backward requires five tensors");
        return false;
    }
    if (query->rank() != 3 || key->rank() != 3 || value->rank() != 3 ||
        output->rank() != 3 || grad_output->rank() != 3) {
        fail(error, "tensor.rank",
             "attention_backward requires rank-3 operands");
        return false;
    }
    const std::size_t batches = query->shape[0];
    const std::size_t q_len = query->shape[1];
    const std::size_t dim = query->shape[2];
    const std::size_t k_len = key->shape[1];
    const std::size_t v_dim = value->shape[2];
    if (key->shape[0] != batches || value->shape[0] != batches ||
        value->shape[1] != k_len || key->shape[2] != dim ||
        output->shape[0] != batches || output->shape[1] != q_len ||
        output->shape[2] != v_dim || grad_output->shape != output->shape) {
        fail(error, "tensor.shape_mismatch",
             "attention_backward input shapes do not match");
        return false;
    }
    if (query->dtype != key->dtype || query->dtype != value->dtype ||
        query->dtype != output->dtype ||
        query->dtype != grad_output->dtype) {
        fail(error, "tensor.dtype_mismatch",
             "attention_backward operands must have the same dtype");
        return false;
    }
    if (mask && (mask->rank() != 2 || mask->shape[0] != q_len ||
                 mask->shape[1] != k_len)) {
        fail(error, "tensor.shape_mismatch",
             "attention_backward mask shape does not match");
        return false;
    }
    if (bias && (bias->rank() != 2 || bias->shape[0] != q_len ||
                 bias->shape[1] != k_len)) {
        fail(error, "tensor.shape_mismatch",
             "attention_backward bias shape does not match");
        return false;
    }
    const double default_scale =
        dim > 0 ? 1.0 / std::sqrt(static_cast<double>(dim)) : 1.0;
    const double factor = has_scale ? scale : default_scale;

    tensor_storage_ptr dq =
        tensor_new_storage(query->dtype, query->shape, error);
    tensor_storage_ptr dk =
        tensor_new_storage(key->dtype, key->shape, error);
    tensor_storage_ptr dv =
        tensor_new_storage(value->dtype, value->shape, error);
    if (!dq || !dk || !dv)
        return false;

    const bool contiguous_inputs =
        query->is_contiguous() && key->is_contiguous() &&
        value->is_contiguous() && output->is_contiguous() &&
        grad_output->is_contiguous() &&
        (!mask || mask->is_contiguous()) && (!bias || bias->is_contiguous());
    if (contiguous_inputs && tensor_simd_avx2_enabled() &&
        (query->dtype == TENSOR_F32 || query->dtype == TENSOR_F64)) {
        std::vector<double> mask_values;
        if (mask) {
            mask_values.resize(q_len * k_len);
            for (std::size_t i = 0; i < mask_values.size(); ++i)
                mask_values[i] = tensor_read_double(*mask, i);
        }
        std::vector<double> bias_entries;
        if (bias) {
            bias_entries.resize(q_len * k_len);
            for (std::size_t i = 0; i < bias_entries.size(); ++i)
                bias_entries[i] = tensor_read_double(*bias, i);
        }
        const double *mask_ptr =
            mask_values.empty() ? nullptr : mask_values.data();
        const double *bias_ptr =
            bias_entries.empty() ? nullptr : bias_entries.data();
        if (query->dtype == TENSOR_F32) {
            tensor_simd_attention_backward_f32(
                reinterpret_cast<const float *>(query->host_bytes() +
                                                query->offset),
                reinterpret_cast<const float *>(key->host_bytes() + key->offset),
                reinterpret_cast<const float *>(value->host_bytes() +
                                               value->offset),
                reinterpret_cast<const float *>(output->host_bytes() +
                                                output->offset),
                reinterpret_cast<const float *>(grad_output->host_bytes() +
                                                grad_output->offset),
                mask_ptr, bias_ptr,
                reinterpret_cast<float *>(dq->host_bytes()),
                reinterpret_cast<float *>(dk->host_bytes()),
                reinterpret_cast<float *>(dv->host_bytes()), batches, q_len,
                k_len, dim, v_dim, static_cast<float>(factor), causal,
                causal_offset);
        } else {
            tensor_simd_attention_backward_f64(
                reinterpret_cast<const double *>(query->host_bytes() +
                                                 query->offset),
                reinterpret_cast<const double *>(key->host_bytes() + key->offset),
                reinterpret_cast<const double *>(value->host_bytes() +
                                                value->offset),
                reinterpret_cast<const double *>(output->host_bytes() +
                                                output->offset),
                reinterpret_cast<const double *>(grad_output->host_bytes() +
                                                grad_output->offset),
                mask_ptr, bias_ptr,
                reinterpret_cast<double *>(dq->host_bytes()),
                reinterpret_cast<double *>(dk->host_bytes()),
                reinterpret_cast<double *>(dv->host_bytes()), batches, q_len,
                k_len, dim, v_dim, factor, causal, causal_offset);
        }
        *grad_query = std::move(dq);
        *grad_key = std::move(dk);
        *grad_value = std::move(dv);
        return true;
    }

    /* Reference implementation: per-row probabilities are recomputed and
     * key/value gradients accumulate in dense batch buffers. */
    std::vector<double> probabilities(k_len, 0.0);
    std::vector<double> deltas(k_len, 0.0);
    std::vector<double> dk_acc(k_len * dim, 0.0);
    std::vector<double> dv_acc(k_len * v_dim, 0.0);
    for (std::size_t b = 0; b < batches; ++b) {
        std::fill(dk_acc.begin(), dk_acc.end(), 0.0);
        std::fill(dv_acc.begin(), dv_acc.end(), 0.0);
        for (std::size_t qi = 0; qi < q_len; ++qi) {
            const std::size_t q_base = (b * q_len + qi) * dim;
            const std::size_t o_base = (b * q_len + qi) * v_dim;
            double largest = -std::numeric_limits<double>::infinity();
            for (std::size_t t = 0; t < k_len; ++t) {
                const bool blocked =
                    (causal && t > causal_offset + qi) ||
                    (mask &&
                     tensor_read_double(*mask, qi * k_len + t) <= 0.0);
                double score = -std::numeric_limits<double>::infinity();
                if (!blocked) {
                    double dot = 0.0;
                    const std::size_t k_base = (b * k_len + t) * dim;
                    for (std::size_t d = 0; d < dim; ++d)
                        dot += tensor_read_double(*query, q_base + d) *
                               tensor_read_double(*key, k_base + d);
                    score = dot * factor;
                    if (bias)
                        score += tensor_read_double(*bias, qi * k_len + t);
                }
                probabilities[t] = score;
                largest = std::max(largest, score);
            }
            double total = 0.0;
            for (std::size_t t = 0; t < k_len; ++t) {
                const double weight = std::exp(probabilities[t] - largest);
                probabilities[t] = weight;
                total += weight;
            }
            if (total > 0.0) {
                for (std::size_t t = 0; t < k_len; ++t)
                    probabilities[t] /= total;
            }
            double dot_out = 0.0;
            for (std::size_t d = 0; d < v_dim; ++d)
                dot_out += tensor_read_double(*grad_output, o_base + d) *
                           tensor_read_double(*output, o_base + d);
            for (std::size_t t = 0; t < k_len; ++t) {
                if (probabilities[t] == 0.0) {
                    deltas[t] = 0.0;
                    continue;
                }
                double dp = 0.0;
                for (std::size_t d = 0; d < v_dim; ++d)
                    dp += tensor_read_double(*grad_output, o_base + d) *
                          tensor_read_double(*value,
                                             (b * k_len + t) * v_dim + d);
                deltas[t] = probabilities[t] * (dp - dot_out);
            }
            /* deltas are gradients of the scaled score; the dot product
             * gradient picks up the scale factor. */
            for (std::size_t d = 0; d < dim; ++d) {
                double sum = 0.0;
                for (std::size_t t = 0; t < k_len; ++t) {
                    if (deltas[t] == 0.0)
                        continue;
                    sum += deltas[t] * factor *
                           tensor_read_double(*key,
                                              (b * k_len + t) * dim + d);
                }
                if (!tensor_write_double(*dq, q_base + d, sum, error))
                    return false;
            }
            for (std::size_t t = 0; t < k_len; ++t) {
                const double delta = deltas[t];
                const double probability = probabilities[t];
                if (delta == 0.0 && probability == 0.0)
                    continue;
                const std::size_t k_base = (b * k_len + t) * dim;
                const std::size_t v_base = (b * k_len + t) * v_dim;
                for (std::size_t d = 0; d < dim; ++d)
                    dk_acc[t * dim + d] +=
                        delta * factor *
                        tensor_read_double(*query, q_base + d);
                for (std::size_t d = 0; d < v_dim; ++d)
                    dv_acc[t * v_dim + d] +=
                        probability *
                        tensor_read_double(*grad_output, o_base + d);
                (void)k_base;
                (void)v_base;
            }
        }
        for (std::size_t t = 0; t < k_len; ++t) {
            for (std::size_t d = 0; d < dim; ++d) {
                if (!tensor_write_double(*dk, (b * k_len + t) * dim + d,
                                         dk_acc[t * dim + d], error))
                    return false;
            }
            for (std::size_t d = 0; d < v_dim; ++d) {
                if (!tensor_write_double(*dv, (b * k_len + t) * v_dim + d,
                                         dv_acc[t * v_dim + d], error))
                    return false;
            }
        }
    }
    *grad_query = std::move(dq);
    *grad_key = std::move(dk);
    *grad_value = std::move(dv);
    return true;
}

bool tensor_sum_squares(const tensor_storage_ptr &a, tensor_number *out,
                        tensor_error *error) {
    if (!a) {
        fail(error, "tensor.shape", "cannot reduce an empty tensor");
        return false;
    }
    const std::size_t count = a->count();
    double total = 0.0;
    if (a->is_contiguous() && a->dtype == TENSOR_F32) {
        total = tensor_simd_sum_squares_f32(
            reinterpret_cast<const float *>(a->host_bytes() + a->offset), count);
    } else if (a->is_contiguous() && a->dtype == TENSOR_F64) {
        total = tensor_simd_sum_squares_f64(
            reinterpret_cast<const double *>(a->host_bytes() + a->offset), count);
    } else {
        for (std::size_t i = 0; i < count; ++i) {
            const double value = tensor_read_double(*a, i);
            total += value * value;
        }
    }
    out->is_int = false;
    out->real = total;
    return true;
}

bool tensor_max_abs(const tensor_storage_ptr &a, tensor_number *out,
                    tensor_error *error) {
    if (!a) {
        fail(error, "tensor.shape", "cannot reduce an empty tensor");
        return false;
    }
    const std::size_t count = a->count();
    double best = 0.0;
    if (a->is_contiguous() && a->dtype == TENSOR_F32) {
        best = tensor_simd_max_abs_f32(
            reinterpret_cast<const float *>(a->host_bytes() + a->offset), count);
    } else if (a->is_contiguous() && a->dtype == TENSOR_F64) {
        best = tensor_simd_max_abs_f64(
            reinterpret_cast<const double *>(a->host_bytes() + a->offset), count);
    } else {
        for (std::size_t i = 0; i < count; ++i)
            best = std::max(best, std::fabs(tensor_read_double(*a, i)));
    }
    out->is_int = false;
    out->real = best;
    return true;
}

bool tensor_attention(const tensor_storage_ptr &query,
                      const tensor_storage_ptr &key,
                      const tensor_storage_ptr &value,
                      const tensor_storage_ptr &mask,
                      const tensor_storage_ptr &bias, bool has_scale,
                      double scale, bool causal, std::int64_t causal_offset,
                      tensor_storage_ptr *out, tensor_error *error) {
    if (!query || !key || !value) {
        fail(error, "tensor.shape", "attention requires three tensors");
        return false;
    }
    if (query->rank() != 3 || key->rank() != 3 || value->rank() != 3) {
        fail(error, "tensor.rank", "attention requires rank-3 operands");
        return false;
    }
    const std::size_t batches = query->shape[0];
    const std::size_t q_len = query->shape[1];
    const std::size_t dim = query->shape[2];
    const std::size_t k_len = key->shape[1];
    const std::size_t v_dim = value->shape[2];
    if (key->shape[0] != batches || value->shape[0] != batches ||
        value->shape[1] != k_len || key->shape[2] != dim) {
        fail(error, "tensor.shape_mismatch",
             "attention input shapes do not match");
        return false;
    }
    if (query->dtype != key->dtype || query->dtype != value->dtype) {
        fail(error, "tensor.dtype_mismatch",
             "attention operands must have the same dtype");
        return false;
    }
    if (causal_offset < 0 ||
        (causal && static_cast<std::size_t>(causal_offset) + q_len > k_len)) {
        fail(error, "tensor.shape_mismatch",
             "causal attention has incompatible offset and key length");
        return false;
    }
    if (mask && (mask->rank() != 2 || mask->shape[0] != q_len ||
                 mask->shape[1] != k_len)) {
        fail(error, "tensor.shape_mismatch",
             "attention mask shape does not match");
        return false;
    }
    if (bias && (bias->rank() != 2 || bias->shape[0] != q_len ||
                 bias->shape[1] != k_len)) {
        fail(error, "tensor.shape_mismatch",
             "attention bias shape does not match");
        return false;
    }
    tensor_storage_ptr q = query;
    tensor_storage_ptr k = key;
    tensor_storage_ptr v = value;
    tensor_storage_ptr m = mask;
    for (tensor_storage_ptr *item : {&q, &k, &v}) {
        if (!(*item)->is_contiguous()) {
            *item = tensor_contiguous_copy(*item, error);
            if (!*item)
                return false;
        }
    }
    if (m && !m->is_contiguous()) {
        m = tensor_contiguous_copy(mask, error);
        if (!m)
            return false;
    }
    tensor_storage_ptr bias_storage = bias;
    if (bias_storage && !bias_storage->is_contiguous()) {
        bias_storage = tensor_contiguous_copy(bias, error);
        if (!bias_storage)
            return false;
    }
    tensor_storage_ptr dst =
        tensor_new_storage(query->dtype, {batches, q_len, v_dim}, error);
    if (!dst)
        return false;
    const double default_scale =
        dim > 0 ? 1.0 / std::sqrt(static_cast<double>(dim)) : 1.0;
    const double factor = has_scale ? scale : default_scale;
    if (q->is_contiguous() && k->is_contiguous() && v->is_contiguous() &&
        (q->dtype == TENSOR_F32 || q->dtype == TENSOR_F64)) {
        std::vector<double> mask_values;
        if (m) {
            mask_values.resize(q_len * k_len);
            for (std::size_t i = 0; i < mask_values.size(); ++i)
                mask_values[i] = tensor_read_double(*m, i);
        }
        std::vector<double> bias_entries;
        if (bias_storage) {
            bias_entries.resize(q_len * k_len);
            for (std::size_t i = 0; i < bias_entries.size(); ++i)
                bias_entries[i] = tensor_read_double(*bias_storage, i);
        }
        const double *bias_ptr =
            bias_entries.empty() ? nullptr : bias_entries.data();
        if (q->dtype == TENSOR_F32) {
            tensor_simd_attention_f32(
                reinterpret_cast<const float *>(q->host_bytes() + q->offset),
                reinterpret_cast<const float *>(k->host_bytes() + k->offset),
                reinterpret_cast<const float *>(v->host_bytes() + v->offset),
                m ? mask_values.data() : nullptr, bias_ptr,
                reinterpret_cast<float *>(dst->host_bytes()), batches, q_len,
                k_len, dim, v_dim, static_cast<float>(factor), causal,
                causal_offset);
        } else {
            tensor_simd_attention_f64(
                reinterpret_cast<const double *>(q->host_bytes() + q->offset),
                reinterpret_cast<const double *>(k->host_bytes() + k->offset),
                reinterpret_cast<const double *>(v->host_bytes() + v->offset),
                m ? mask_values.data() : nullptr, bias_ptr,
                reinterpret_cast<double *>(dst->host_bytes()), batches, q_len,
                k_len, dim, v_dim, factor, causal, causal_offset);
        }
        *out = std::move(dst);
        return true;
    }
    const double neg_inf = -std::numeric_limits<double>::infinity();
    std::vector<double> scores(k_len, 0.0);
    for (std::size_t b = 0; b < batches; ++b) {
        for (std::size_t qi = 0; qi < q_len; ++qi) {
            const std::size_t q_base = (b * q_len + qi) * dim;
            double largest = neg_inf;
            for (std::size_t t = 0; t < k_len; ++t) {
                const bool blocked =
                    (causal && t > causal_offset + qi) ||
                    (m && tensor_read_double(*m, qi * k_len + t) <= 0.0);
                double score = neg_inf;
                if (!blocked) {
                    double dot = 0.0;
                    const std::size_t k_base = (b * k_len + t) * dim;
                    for (std::size_t d = 0; d < dim; ++d)
                        dot += tensor_read_double(*q, q_base + d) *
                               tensor_read_double(*k, k_base + d);
                    score = dot * factor;
                    if (bias_storage)
                        score += tensor_read_double(*bias_storage,
                                                    qi * k_len + t);
                }
                scores[t] = score;
                if (score > largest)
                    largest = score;
            }
            double total = 0.0;
            for (std::size_t t = 0; t < k_len; ++t) {
                const double weight = std::exp(scores[t] - largest);
                scores[t] = weight;
                total += weight;
            }
            const std::size_t out_base = (b * q_len + qi) * v_dim;
            for (std::size_t d = 0; d < v_dim; ++d) {
                double sum = 0.0;
                for (std::size_t t = 0; t < k_len; ++t) {
                    if (scores[t] == 0.0)
                        continue;
                    sum += scores[t] *
                           tensor_read_double(*v, (b * k_len + t) * v_dim + d);
                }
                if (!tensor_write_double(*dst, out_base + d,
                                         sum / total, error))
                    return false;
            }
        }
    }
    *out = std::move(dst);
    return true;
}

namespace {

template <typename T>
void rms_norm_rows(const T *in, T *out, const double *weight,
                   std::size_t rows, std::size_t width, double eps) {
    for (std::size_t row = 0; row < rows; ++row) {
        const std::size_t base = row * width;
        double total = 0.0;
        for (std::size_t j = 0; j < width; ++j) {
            const double value = static_cast<double>(in[base + j]);
            total += value * value;
        }
        const double scale =
            1.0 / std::sqrt(total / static_cast<double>(width) + eps);
        for (std::size_t j = 0; j < width; ++j) {
            double value = static_cast<double>(in[base + j]) * scale;
            if (weight)
                value *= weight[j];
            out[base + j] = static_cast<T>(value);
        }
    }
}

} // namespace

bool tensor_rms_norm(const tensor_storage_ptr &src, double eps,
                     const tensor_storage_ptr &weight,
                     tensor_storage_ptr *out, tensor_error *error) {
    if (!src) {
        fail(error, "tensor.shape", "cannot normalize an empty tensor");
        return false;
    }
    if (src->rank() == 0) {
        fail(error, "tensor.rank",
             "rms_norm requires at least one dimension");
        return false;
    }
    const std::size_t width = src->shape[src->rank() - 1];
    if (weight && (weight->rank() != 1 || weight->shape[0] != width)) {
        fail(error, "tensor.shape_mismatch",
             "rms_norm weight length does not match the last dimension");
        return false;
    }
    tensor_storage_ptr dst = tensor_new_storage(src->dtype, src->shape, error);
    if (!dst)
        return false;
    const std::size_t count = src->count();
    if (count == 0 || width == 0) {
        *out = std::move(dst);
        return true;
    }
    tensor_storage_ptr source = src;
    if (!source->is_contiguous()) {
        source = tensor_contiguous_copy(src, error);
        if (!source)
            return false;
    }
    std::vector<double> factors;
    if (weight) {
        factors.resize(width);
        for (std::size_t j = 0; j < width; ++j)
            factors[j] = tensor_read_double(*weight, j);
    }
    const double *weight_ptr = weight ? factors.data() : nullptr;
    const std::size_t rows = count / width;
    auto run_rows = [&](std::size_t begin, std::size_t row_count) {
        if (source->dtype == TENSOR_F32) {
            rms_norm_rows(
                reinterpret_cast<const float *>(source->host_bytes() +
                                                source->offset) +
                    begin * width,
                reinterpret_cast<float *>(dst->host_bytes()) + begin * width,
                weight_ptr, row_count, width, eps);
        } else if (source->dtype == TENSOR_F64) {
            rms_norm_rows(
                reinterpret_cast<const double *>(source->host_bytes() +
                                                 source->offset) +
                    begin * width,
                reinterpret_cast<double *>(dst->host_bytes()) + begin * width,
                weight_ptr, row_count, width, eps);
        } else {
            for (std::size_t row = begin; row < begin + row_count; ++row) {
                const std::size_t base = row * width;
                double total = 0.0;
                for (std::size_t j = 0; j < width; ++j) {
                    const double value =
                        tensor_read_double(*source, base + j);
                    total += value * value;
                }
                const double scale = 1.0 / std::sqrt(
                    total / static_cast<double>(width) + eps);
                for (std::size_t j = 0; j < width; ++j) {
                    double value =
                        tensor_read_double(*source, base + j) * scale;
                    if (weight_ptr)
                        value *= weight_ptr[j];
                    if (!tensor_write_double(*dst, base + j, value, error))
                        return;
                }
            }
        }
    };
    const std::size_t blocks =
        ski::tensor_parallel::matmul_worth_parallelizing(rows, width, 1)
            ? std::min(static_cast<std::size_t>(
                           ski::tensor_parallel::threads()),
                       rows)
            : 1;
    if (blocks <= 1) {
        run_rows(0, rows);
    } else {
        const std::size_t chunk = (rows + blocks - 1) / blocks;
        ski::tensor_parallel::parallel_for_blocks(
            blocks, [&](std::size_t block) {
                const std::size_t begin = block * chunk;
                if (begin >= rows)
                    return;
                run_rows(begin, std::min(chunk, rows - begin));
            });
    }
    *out = std::move(dst);
    return true;
}

bool tensor_layer_norm(const tensor_storage_ptr &src,
                       double eps,
                       const tensor_storage_ptr &weight,
                       const tensor_storage_ptr &bias,
                       const tensor_storage_ptr &residual,
                       tensor_storage_ptr *out, tensor_error *error) {
    if (!src) {
        fail(error, "tensor.shape", "cannot normalize an empty tensor");
        return false;
    }
    if (src->rank() == 0) {
        fail(error, "tensor.rank",
             "layer_norm requires at least one dimension");
        return false;
    }
    const std::size_t width = src->shape[src->rank() - 1];
    if (weight && (weight->rank() != 1 || weight->shape[0] != width)) {
        fail(error, "tensor.shape_mismatch",
             "layer_norm weight length does not match the last dimension");
        return false;
    }
    if (bias && (bias->rank() != 1 || bias->shape[0] != width)) {
        fail(error, "tensor.shape_mismatch",
             "layer_norm bias length does not match the last dimension");
        return false;
    }
    if (residual && residual->shape != src->shape) {
        fail(error, "tensor.shape_mismatch",
             "layer_norm residual shape does not match");
        return false;
    }
    tensor_storage_ptr dst = tensor_new_storage(src->dtype, src->shape, error);
    if (!dst)
        return false;
    const std::size_t count = src->count();
    if (count == 0 || width == 0) {
        *out = std::move(dst);
        return true;
    }
    tensor_storage_ptr source = src;
    if (!source->is_contiguous()) {
        source = tensor_contiguous_copy(src, error);
        if (!source)
            return false;
    }
    tensor_storage_ptr residual_values = residual;
    if (residual_values && !residual_values->is_contiguous()) {
        residual_values = tensor_contiguous_copy(residual, error);
        if (!residual_values)
            return false;
    }
    std::vector<double> factors;
    std::vector<double> offsets;
    if (weight) {
        factors.resize(width);
        for (std::size_t j = 0; j < width; ++j)
            factors[j] = tensor_read_double(*weight, j);
    }
    if (bias) {
        offsets.resize(width);
        for (std::size_t j = 0; j < width; ++j)
            offsets[j] = tensor_read_double(*bias, j);
    }
    const std::size_t rows = count / width;
    const double *weight_ptr = weight ? factors.data() : nullptr;
    const double *bias_ptr = bias ? offsets.data() : nullptr;

    if (source->dtype == TENSOR_F32) {
        layer_norm_rows(
            reinterpret_cast<const float *>(source->host_bytes() + source->offset),
            reinterpret_cast<float *>(dst->host_bytes()), weight_ptr, bias_ptr,
            residual_values
                ? reinterpret_cast<const float *>(residual_values->host_bytes() +
                                                  residual_values->offset)
                : nullptr,
            rows, width, eps);
        *out = std::move(dst);
        return true;
    }
    if (source->dtype == TENSOR_F64) {
        layer_norm_rows(
            reinterpret_cast<const double *>(source->host_bytes() + source->offset),
            reinterpret_cast<double *>(dst->host_bytes()), weight_ptr, bias_ptr,
            residual_values
                ? reinterpret_cast<const double *>(residual_values->host_bytes() +
                                                   residual_values->offset)
                : nullptr,
            rows, width, eps);
        *out = std::move(dst);
        return true;
    }
    for (std::size_t row = 0; row < rows; ++row) {
        const std::size_t base = row * width;
        double mean = 0.0;
        double m2 = 0.0;
        for (std::size_t j = 0; j < width; ++j) {
            double value = tensor_read_double(*source, base + j);
            if (residual_values)
                value += tensor_read_double(*residual_values, base + j);
            const double delta = value - mean;
            mean += delta / static_cast<double>(j + 1);
            m2 += delta * (value - mean);
        }
        const double variance = m2 / static_cast<double>(width);
        const double scale = 1.0 / std::sqrt(variance + eps);
        for (std::size_t j = 0; j < width; ++j) {
            double value = tensor_read_double(*source, base + j);
            if (residual_values)
                value += tensor_read_double(*residual_values, base + j);
            double normalized = (value - mean) * scale;
            if (weight_ptr)
                normalized *= weight_ptr[j];
            if (bias_ptr)
                normalized += bias_ptr[j];
            if (!tensor_write_double(*dst, base + j, normalized, error))
                return false;
        }
    }
    *out = std::move(dst);
    return true;
}

bool tensor_add_bias(const tensor_storage_ptr &src,
                     const tensor_storage_ptr &bias,
                     tensor_storage_ptr *out, tensor_error *error) {
    if (!src || !bias) {
        fail(error, "tensor.shape", "add_bias requires two tensors");
        return false;
    }
    if (src->rank() == 0) {
        fail(error, "tensor.rank", "add_bias requires rank >= 1");
        return false;
    }
    if (bias->rank() != 1) {
        fail(error, "tensor.rank", "add_bias bias must be rank 1");
        return false;
    }
    const std::size_t width = src->shape[src->rank() - 1];
    if (bias->shape[0] != width) {
        fail(error, "tensor.shape_mismatch",
             "add_bias bias length does not match the last dimension");
        return false;
    }
    tensor_storage_ptr dst = tensor_new_storage(src->dtype, src->shape, error);
    if (!dst)
        return false;
    const std::size_t count = src->count();
    if (count == 0) {
        *out = std::move(dst);
        return true;
    }
    /* The bias is tiny: read it once, then stream the tensor in one pass. */
    std::vector<double> factors(width);
    for (std::size_t j = 0; j < width; ++j)
        factors[j] = tensor_read_double(*bias, j);

    if (src->is_contiguous() &&
        (src->dtype == TENSOR_F32 || src->dtype == TENSOR_F64)) {
        const std::size_t rows = count / width;
        if (src->dtype == TENSOR_F32) {
            const float *in = reinterpret_cast<const float *>(
                src->host_bytes() + src->offset);
            float *target = reinterpret_cast<float *>(dst->host_bytes());
            for (std::size_t i = 0; i < rows; ++i) {
                const float *line = in + i * width;
                float *out_line = target + i * width;
                for (std::size_t j = 0; j < width; ++j)
                    out_line[j] = line[j] + static_cast<float>(factors[j]);
            }
        } else {
            const double *in = reinterpret_cast<const double *>(
                src->host_bytes() + src->offset);
            double *target = reinterpret_cast<double *>(dst->host_bytes());
            for (std::size_t i = 0; i < rows; ++i) {
                const double *line = in + i * width;
                double *out_line = target + i * width;
                for (std::size_t j = 0; j < width; ++j)
                    out_line[j] = line[j] + factors[j];
            }
        }
        *out = std::move(dst);
        return true;
    }
    std::size_t index = 0;
    for (std::size_t i = 0; i < count / width && index < count; ++i) {
        for (std::size_t j = 0; j < width; ++j, ++index) {
            const double value = tensor_read_double(*src, index) + factors[j];
            if (!tensor_write_double(*dst, index, value, error))
                return false;
        }
    }
    *out = std::move(dst);
    return true;
}

bool tensor_cross_entropy(const tensor_storage_ptr &logits,
                          const tensor_storage_ptr &targets,
                          tensor_number *out, tensor_error *error) {
    if (!logits || !targets) {
        fail(error, "tensor.shape", "cross_entropy requires two tensors");
        return false;
    }
    if (logits->rank() != 2) {
        fail(error, "tensor.rank", "cross_entropy requires rank-2 logits");
        return false;
    }
    if (targets->rank() != 1) {
        fail(error, "tensor.rank", "cross_entropy requires rank-1 targets");
        return false;
    }
    const std::size_t rows = logits->shape[0];
    const std::size_t classes = logits->shape[1];
    if (targets->shape[0] != rows) {
        fail(error, "tensor.shape_mismatch",
             "cross_entropy target count does not match logits rows");
        return false;
    }
    out->is_int = false;
    out->real = 0.0;
    if (rows == 0 || classes == 0) {
        return true;
    }
    tensor_storage_ptr logit_values = logits;
    if (!logit_values->is_contiguous()) {
        logit_values = tensor_contiguous_copy(logits, error);
        if (!logit_values)
            return false;
    }
    tensor_storage_ptr target_values = targets;
    if (!target_values->is_contiguous()) {
        target_values = tensor_contiguous_copy(targets, error);
        if (!target_values)
            return false;
    }

    /* One row is read twice (max, then the exp sum) but stays in cache; the
     * whole logits matrix is streamed once instead of four times. */
    std::atomic<int> invalid_target{0};
    auto row_loss = [&](std::size_t row) -> double {
        const std::size_t base = row * classes;
        double maximum = tensor_read_double(*logit_values, base);
        for (std::size_t j = 1; j < classes; ++j)
            maximum = std::max(maximum,
                               tensor_read_double(*logit_values, base + j));
        double total = 0.0;
        for (std::size_t j = 0; j < classes; ++j)
            total += std::exp(
                tensor_read_double(*logit_values, base + j) - maximum);
        /* Integer targets are read exactly; float targets truncate like
         * the script reference's int(...). */
        std::int64_t target = 0;
        if (is_integer_dtype(target_values->dtype)) {
            if (!read_integer(*target_values, row, &target)) {
                invalid_target.store(1);
                return 0.0;
            }
        } else {
            target = static_cast<std::int64_t>(
                tensor_read_double(*target_values, row));
        }
        if (target < 0 || target >= static_cast<std::int64_t>(classes)) {
            invalid_target.store(1);
            return 0.0;
        }
        const double log_sum_exp = maximum + std::log(total);
        return log_sum_exp -
               tensor_read_double(*logit_values, base + (std::size_t)target);
    };

    double total_loss = 0.0;
    if (ski::tensor_parallel::matmul_worth_parallelizing(rows, classes, 1) &&
        ski::tensor_parallel::threads() > 1) {
        const std::size_t blocks = std::min(
            static_cast<std::size_t>(ski::tensor_parallel::threads()), rows);
        std::vector<double> partials(blocks, 0.0);
        const std::size_t chunk = (rows + blocks - 1) / blocks;
        ski::tensor_parallel::parallel_for_blocks(
            blocks, [&](std::size_t block) {
                const std::size_t begin = block * chunk;
                if (begin >= rows)
                    return;
                const std::size_t end = std::min(rows, begin + chunk);
                double local = 0.0;
                for (std::size_t row = begin; row < end; ++row) {
                    if (invalid_target.load(std::memory_order_relaxed))
                        break;
                    local += row_loss(row);
                }
                partials[block] = local;
            });
        for (double partial : partials)
            total_loss += partial;
    } else {
        for (std::size_t row = 0; row < rows; ++row)
            total_loss += row_loss(row);
    }
    if (invalid_target.load()) {
        fail(error, "tensor.index", "cross_entropy target out of range");
        return false;
    }
    out->real = total_loss / static_cast<double>(rows);
    return true;
}

bool tensor_matmul(const tensor_storage_ptr &a, const tensor_storage_ptr &b,
                   tensor_storage_ptr *out, tensor_error *error) {
    if (!a || !b) {
        fail(error, "tensor.shape", "cannot multiply an empty tensor");
        return false;
    }
    if (a->rank() != 2 || b->rank() != 2) {
        fail(error, "tensor.rank", "tensor.matmul requires rank-2 operands");
        return false;
    }
    if (a->dtype != b->dtype) {
        fail(error, "tensor.dtype_mismatch",
             "matmul operands must have the same dtype");
        return false;
    }
    if (a->shape[1] != b->shape[0]) {
        fail(error, "tensor.shape_mismatch",
             "matmul inner dimensions do not match");
        return false;
    }
    tensor_storage_ptr left = a;
    tensor_storage_ptr right = b;
    if (!left->is_contiguous()) {
        left = tensor_contiguous_copy(a, error);
        if (!left)
            return false;
    }
    if (!right->is_contiguous()) {
        right = tensor_contiguous_copy(b, error);
        if (!right)
            return false;
    }

    const std::size_t m = a->shape[0];
    const std::size_t k = a->shape[1];
    const std::size_t n = b->shape[1];
    const tensor_dtype result_dtype =
        a->dtype == TENSOR_I8 || a->dtype == TENSOR_U8 ? TENSOR_I32
                                                       : a->dtype;
    tensor_storage_ptr dst =
        tensor_new_storage(result_dtype, {m, n}, error);
    if (!dst)
        return false;

    if (tensor_dtype_is_complex(a->dtype)) {
        if (a->dtype == TENSOR_C64) {
            tensor_simd_matmul_c64(
                reinterpret_cast<const float *>(left->host_bytes() + left->offset),
                reinterpret_cast<const float *>(right->host_bytes() + right->offset),
                reinterpret_cast<float *>(dst->host_bytes()), m, k, n);
        } else {
            tensor_simd_matmul_c128(
                reinterpret_cast<const double *>(left->host_bytes() + left->offset),
                reinterpret_cast<const double *>(right->host_bytes() + right->offset),
                reinterpret_cast<double *>(dst->host_bytes()), m, k, n);
        }
        *out = std::move(dst);
        return true;
    }

    if (a->dtype == TENSOR_I8) {
        const std::int8_t *l = reinterpret_cast<const std::int8_t *>(
            left->host_bytes() + left->offset);
        const std::int8_t *r = reinterpret_cast<const std::int8_t *>(
            right->host_bytes() + right->offset);
        std::int32_t *target =
            reinterpret_cast<std::int32_t *>(dst->host_bytes());
        tensor_simd_matmul_i8(l, r, target, m, k, n);
        *out = std::move(dst);
        return true;
    }

    if (a->dtype == TENSOR_U8) {
        const std::uint8_t *l = reinterpret_cast<const std::uint8_t *>(
            left->host_bytes() + left->offset);
        const std::uint8_t *r = reinterpret_cast<const std::uint8_t *>(
            right->host_bytes() + right->offset);
        std::int32_t *target =
            reinterpret_cast<std::int32_t *>(dst->host_bytes());
        tensor_simd_matmul_u8(l, r, target, m, k, n);
        *out = std::move(dst);
        return true;
    }

    if (a->dtype == TENSOR_I32) {
        const std::int32_t *l = reinterpret_cast<const std::int32_t *>(
            left->host_bytes() + left->offset);
        const std::int32_t *r = reinterpret_cast<const std::int32_t *>(
            right->host_bytes() + right->offset);
        std::int32_t *target =
            reinterpret_cast<std::int32_t *>(dst->host_bytes());
        if (!tensor_simd_matmul_i32(l, r, target, m, k, n)) {
            fail(error, "tensor.overflow", "integer matmul overflow");
            return false;
        }
        *out = std::move(dst);
        return true;
    }

    if (a->dtype == TENSOR_I16) {
        const std::int16_t *l = reinterpret_cast<const std::int16_t *>(
            left->host_bytes() + left->offset);
        const std::int16_t *r = reinterpret_cast<const std::int16_t *>(
            right->host_bytes() + right->offset);
        std::int16_t *target =
            reinterpret_cast<std::int16_t *>(dst->host_bytes());
        if (!tensor_simd_matmul_i16(l, r, target, m, k, n)) {
            fail(error, "tensor.overflow", "integer matmul overflow");
            return false;
        }
        *out = std::move(dst);
        return true;
    }

    if (is_integer_dtype(a->dtype)) {
        /* Large integer products are compute-bound, so the scalar loop is
         * split by output rows.  Each element keeps the sequential order;
         * failures are recorded and reported once on the caller thread. */
        if (ski::tensor_parallel::matmul_worth_parallelizing(m, k, n) &&
            ski::tensor_parallel::threads() > 1) {
            std::atomic<int> failure{0};
            auto run_rows = [&](std::size_t begin, std::size_t rows) {
                for (std::size_t i = begin; i < begin + rows; ++i) {
                    if (failure.load(std::memory_order_relaxed) != 0)
                        return;
                    for (std::size_t j = 0; j < n; ++j) {
                        std::int64_t sum = 0;
                        for (std::size_t p = 0; p < k; ++p) {
                            std::int64_t lvalue = 0;
                            std::int64_t rvalue = 0;
                            std::int64_t product = 0;
                            if (!read_integer(*left, i * k + p, &lvalue) ||
                                !read_integer(*right, p * n + j, &rvalue)) {
                                failure.store(1);
                                return;
                            }
                            if (!checked_mul_i64(lvalue, rvalue, &product) ||
                                !checked_add_i64(sum, product, &sum)) {
                                failure.store(2);
                                return;
                            }
                        }
                        tensor_error ignored;
                        if (!tensor_write_int64(*dst, i * n + j, sum,
                                                &ignored)) {
                            failure.store(2);
                            return;
                        }
                    }
                }
            };
            const std::size_t blocks = std::min(
                static_cast<std::size_t>(ski::tensor_parallel::threads()),
                m);
            const std::size_t rows = (m + blocks - 1) / blocks;
            ski::tensor_parallel::parallel_for_blocks(
                blocks, [&](std::size_t block) {
                    const std::size_t begin = block * rows;
                    if (begin >= m)
                        return;
                    run_rows(begin, std::min(rows, m - begin));
                });
            const int reason = failure.load();
            if (reason == 2) {
                fail(error, "tensor.overflow", "integer matmul overflow");
                return false;
            }
            if (reason != 0) {
                fail(error, "tensor.index", "invalid tensor element index");
                return false;
            }
            *out = std::move(dst);
            return true;
        }
        for (std::size_t i = 0; i < m; ++i) {
            for (std::size_t j = 0; j < n; ++j) {
                std::int64_t sum = 0;
                for (std::size_t p = 0; p < k; ++p) {
                    std::int64_t lvalue = 0;
                    std::int64_t rvalue = 0;
                    std::int64_t product = 0;
                    if (!read_integer(*left, i * k + p, &lvalue) ||
                        !read_integer(*right, p * n + j, &rvalue)) {
                        fail(error, "tensor.index",
                             "invalid tensor element index");
                        return false;
                    }
                    if (!checked_mul_i64(lvalue, rvalue, &product) ||
                        !checked_add_i64(sum, product, &sum)) {
                        fail(error, "tensor.overflow",
                             "integer matmul overflow");
                        return false;
                    }
                }
                if (!tensor_write_int64(*dst, i * n + j, sum, error))
                    return false;
            }
        }
        *out = std::move(dst);
        return true;
    }

    if (a->dtype == TENSOR_F32) {
        const float *l = reinterpret_cast<const float *>(
            left->host_bytes() + left->offset);
        const float *r = reinterpret_cast<const float *>(
            right->host_bytes() + right->offset);
        float *target = reinterpret_cast<float *>(dst->host_bytes());
        if (tensor_simd_avx2_enabled())
            tensor_simd_matmul_f32(l, r, target, m, k, n);
        else
            tensor_kernel_matmul_f32(l, r, target, m, k, n);
    } else if (a->dtype == TENSOR_F64) {
        const double *l = reinterpret_cast<const double *>(
            left->host_bytes() + left->offset);
        const double *r = reinterpret_cast<const double *>(
            right->host_bytes() + right->offset);
        double *target = reinterpret_cast<double *>(dst->host_bytes());
        if (tensor_simd_avx2_enabled())
            tensor_simd_matmul_f64(l, r, target, m, k, n);
        else
            tensor_kernel_matmul_f64(l, r, target, m, k, n);
    } else if (a->dtype == TENSOR_F16) {
        const std::uint16_t *l = reinterpret_cast<const std::uint16_t *>(
            left->host_bytes() + left->offset);
        const std::uint16_t *r = reinterpret_cast<const std::uint16_t *>(
            right->host_bytes() + right->offset);
        std::uint16_t *target =
            reinterpret_cast<std::uint16_t *>(dst->host_bytes());
        tensor_simd_matmul_f16(l, r, target, m, k, n);
    } else if (a->dtype == TENSOR_BF16) {
        const std::uint16_t *l = reinterpret_cast<const std::uint16_t *>(
            left->host_bytes() + left->offset);
        const std::uint16_t *r = reinterpret_cast<const std::uint16_t *>(
            right->host_bytes() + right->offset);
        std::uint16_t *target =
            reinterpret_cast<std::uint16_t *>(dst->host_bytes());
        tensor_simd_matmul_bf16(l, r, target, m, k, n);
    } else {
        for (std::size_t i = 0; i < m; ++i) {
            for (std::size_t j = 0; j < n; ++j) {
                double sum = 0.0;
                for (std::size_t p = 0; p < k; ++p)
                    sum += tensor_read_double(*left, i * k + p) *
                           tensor_read_double(*right, p * n + j);
                if (!tensor_write_double(*dst, i * n + j, sum, error))
                    return false;
            }
        }
    }
    *out = std::move(dst);
    return true;
}

namespace {

bool mul_size(std::size_t a, std::size_t b, std::size_t *out) {
    if (a != 0 && b > std::numeric_limits<std::size_t>::max() / a)
        return false;
    *out = a * b;
    return true;
}

bool add_size(std::size_t a, std::size_t b, std::size_t *out) {
    if (a > std::numeric_limits<std::size_t>::max() - b)
        return false;
    *out = a + b;
    return true;
}

bool product_size(const std::vector<std::size_t> &shape, std::size_t begin,
                  std::size_t end, std::size_t *out) {
    std::size_t value = 1;
    for (std::size_t i = begin; i < end; ++i) {
        if (shape[i] != 0 &&
            value > std::numeric_limits<std::size_t>::max() / shape[i])
            return false;
        value *= shape[i];
    }
    *out = value;
    return true;
}

} // namespace

bool tensor_broadcast_to(const tensor_storage_ptr &src,
                         const std::vector<std::size_t> &shape,
                         tensor_storage_ptr *out, tensor_error *error) {
    if (!src) {
        fail(error, "tensor.shape", "cannot broadcast an empty tensor");
        return false;
    }
    if (shape.size() < src->rank() || shape.size() > kMaxTensorRank) {
        fail(error, "tensor.rank", "broadcast target rank is invalid");
        return false;
    }
    if (!src->is_contiguous()) {
        fail(error, "tensor.not_contiguous",
             "broadcast_to requires a contiguous source");
        return false;
    }
    const std::size_t shift = shape.size() - src->rank();
    for (std::size_t i = 0; i < src->rank(); ++i) {
        const std::size_t target = shape[shift + i];
        if (src->shape[i] != 1 && src->shape[i] != target) {
            fail(error, "tensor.shape_mismatch",
                 "broadcast_to cannot expand this dimension");
            return false;
        }
    }
    tensor_storage_ptr dst = tensor_new_storage(src->dtype, shape, error);
    if (!dst)
        return false;
    const std::size_t count = dst->count();
    const std::size_t itemsize = src->itemsize();
    for (std::size_t flat = 0; flat < count; ++flat) {
        std::size_t remaining = flat;
        std::size_t src_flat = 0;
        std::size_t stride = 1;
        for (std::size_t d = shape.size(); d-- > 0;) {
            const std::size_t coord = remaining % shape[d];
            remaining /= shape[d];
            if (d >= shift) {
                const std::size_t sd = d - shift;
                const std::size_t index =
                    src->shape[sd] == 1 ? 0 : coord;
                src_flat += index * stride;
                stride *= src->shape[sd];
            }
        }
        std::memcpy(dst->host_bytes() + flat * itemsize,
                    src->host_bytes() + src->offset + src_flat * itemsize,
                    itemsize);
    }
    *out = std::move(dst);
    return true;
}

bool tensor_concat(const std::vector<tensor_storage_ptr> &inputs,
                   std::size_t dim, tensor_storage_ptr *out,
                   tensor_error *error) {
    if (inputs.empty()) {
        fail(error, "tensor.shape", "concat requires at least one tensor");
        return false;
    }
    const tensor_storage_ptr &first = inputs.front();
    if (!first || dim >= first->rank()) {
        fail(error, "tensor.rank", "concat dimension is out of range");
        return false;
    }
    std::vector<std::size_t> shape = first->shape;
    shape[dim] = 0;
    for (const auto &input : inputs) {
        if (!input || input->dtype != first->dtype ||
            input->rank() != first->rank()) {
            fail(error, "tensor.dtype_mismatch",
                 "concat inputs must share rank and dtype");
            return false;
        }
        if (!input->is_contiguous()) {
            fail(error, "tensor.not_contiguous",
                 "concat requires contiguous inputs");
            return false;
        }
        for (std::size_t d = 0; d < first->rank(); ++d) {
            if (d != dim && input->shape[d] != first->shape[d]) {
                fail(error, "tensor.shape_mismatch",
                     "concat shapes differ outside the concat dimension");
                return false;
            }
        }
        shape[dim] += input->shape[dim];
    }
    tensor_storage_ptr dst = tensor_new_storage(first->dtype, shape, error);
    if (!dst)
        return false;
    std::size_t outer = 0;
    std::size_t inner = 0;
    if (!product_size(first->shape, 0, dim, &outer) ||
        !product_size(first->shape, dim + 1, first->rank(), &inner)) {
        fail(error, "tensor.overflow", "concat shape overflows");
        return false;
    }
    const std::size_t itemsize = first->itemsize();
    std::size_t offset = 0;
    for (const auto &input : inputs) {
        const std::size_t block = input->shape[dim] * inner;
        const std::size_t block_bytes = block * itemsize;
        if (block_bytes == 0) {
            offset += input->shape[dim];
            continue;
        }
        for (std::size_t o = 0; o < outer; ++o) {
            std::memcpy(dst->host_bytes() +
                            (o * shape[dim] + offset) * inner * itemsize,
                        input->host_bytes() + input->offset +
                            o * block * itemsize,
                        block_bytes);
        }
        offset += input->shape[dim];
    }
    *out = std::move(dst);
    return true;
}

bool tensor_split(const tensor_storage_ptr &src, std::size_t dim,
                  std::size_t parts, std::vector<tensor_storage_ptr> *out,
                  tensor_error *error) {
    if (!src || dim >= src->rank() || parts == 0 ||
        src->shape[dim] % parts != 0) {
        fail(error, "tensor.shape_mismatch",
             "split requires an evenly divisible dimension");
        return false;
    }
    const std::size_t part = src->shape[dim] / parts;
    std::vector<tensor_storage_ptr> result;
    result.reserve(parts);
    for (std::size_t i = 0; i < parts; ++i) {
        std::vector<std::size_t> shape = src->shape;
        shape[dim] = part;
        std::size_t offset = src->offset;
        std::size_t delta = 0;
        if (!mul_size(i * part, src->strides[dim], &delta) ||
            !mul_size(delta, src->itemsize(), &delta) ||
            !add_size(offset, delta, &offset)) {
            fail(error, "tensor.overflow", "split offset overflows");
            return false;
        }
        tensor_storage_ptr view = tensor_make_view(
            src, std::move(shape), src->strides, offset, error);
        if (!view)
            return false;
        result.push_back(std::move(view));
    }
    if (out)
        *out = std::move(result);
    return true;
}

bool tensor_index_select(const tensor_storage_ptr &src,
                         const tensor_storage_ptr &indices, std::size_t dim,
                         tensor_storage_ptr *out, tensor_error *error) {
    if (!src || !indices || dim >= src->rank() || indices->rank() != 1) {
        fail(error, "tensor.rank",
             "index_select requires a vector of indices");
        return false;
    }
    if (indices->dtype != TENSOR_I32 && indices->dtype != TENSOR_I64) {
        fail(error, "tensor.dtype_mismatch",
             "index_select indices must be i32 or i64");
        return false;
    }
    if (!src->is_contiguous() || !indices->is_contiguous()) {
        fail(error, "tensor.not_contiguous",
             "index_select requires contiguous inputs");
        return false;
    }
    std::vector<std::size_t> shape = src->shape;
    shape[dim] = indices->count();
    tensor_storage_ptr dst = tensor_new_storage(src->dtype, shape, error);
    if (!dst)
        return false;
    std::size_t outer = 0;
    std::size_t inner = 0;
    if (!product_size(src->shape, 0, dim, &outer) ||
        !product_size(src->shape, dim + 1, src->rank(), &inner)) {
        fail(error, "tensor.overflow", "index_select shape overflows");
        return false;
    }
    const std::size_t itemsize = src->itemsize();
    const std::size_t src_dim = src->shape[dim];
    for (std::size_t o = 0; o < outer; ++o) {
        for (std::size_t k = 0; k < indices->count(); ++k) {
            std::int64_t index = 0;
            if (indices->dtype == TENSOR_I32) {
                std::int32_t narrow = 0;
                std::memcpy(&narrow, indices->host_bytes() + indices->offset +
                                        k * sizeof(narrow), sizeof(narrow));
                index = narrow;
            } else {
                std::memcpy(&index, indices->host_bytes() + indices->offset +
                                       k * sizeof(index), sizeof(index));
            }
            if (index < 0 || static_cast<std::size_t>(index) >= src_dim) {
                fail(error, "tensor.index", "index_select index out of range");
                return false;
            }
            std::memcpy(dst->host_bytes() + (o * shape[dim] + k) * inner * itemsize,
                        src->host_bytes() + src->offset +
                            (o * src_dim + static_cast<std::size_t>(index)) *
                                inner * itemsize,
                        inner * itemsize);
        }
    }
    *out = std::move(dst);
    return true;
}

bool tensor_bmm(const tensor_storage_ptr &a, const tensor_storage_ptr &b,
                tensor_storage_ptr *out, tensor_error *error) {
    if (!a || !b || a->rank() != 3 || b->rank() != 3) {
        fail(error, "tensor.rank", "bmm requires rank-3 operands");
        return false;
    }
    if (a->dtype != b->dtype || a->shape[0] != b->shape[0] ||
        a->shape[2] != b->shape[1]) {
        fail(error, "tensor.shape_mismatch", "bmm operand shapes do not match");
        return false;
    }
    if (!a->is_contiguous() || !b->is_contiguous()) {
        fail(error, "tensor.not_contiguous", "bmm requires contiguous operands");
        return false;
    }
    const std::size_t batches = a->shape[0];
    const std::size_t m = a->shape[1];
    const std::size_t k = a->shape[2];
    const std::size_t n = b->shape[2];
    const tensor_dtype result_dtype =
        a->dtype == TENSOR_I8 || a->dtype == TENSOR_U8 ? TENSOR_I32
                                                       : a->dtype;
    tensor_storage_ptr dst =
        tensor_new_storage(result_dtype, {batches, m, n}, error);
    if (!dst)
        return false;
    const std::size_t input_itemsize = a->itemsize();
    const std::size_t output_itemsize = dst->itemsize();
    for (std::size_t batch = 0; batch < batches; ++batch) {
        tensor_storage_ptr av = tensor_make_view(
            a, {m, k}, {k, 1},
            a->offset + batch * m * k * input_itemsize, error);
        tensor_storage_ptr bv = tensor_make_view(
            b, {k, n}, {n, 1},
            b->offset + batch * k * n * input_itemsize, error);
        if (!av || !bv) {
            fail(error, "tensor.shape", "bmm view creation failed");
            return false;
        }
        tensor_storage_ptr product;
        if (!tensor_matmul(av, bv, &product, error))
            return false;
        std::memcpy(
            dst->host_bytes() + batch * m * n * output_itemsize,
            product->host_bytes() + product->offset,
            m * n * output_itemsize);
    }
    *out = std::move(dst);
    return true;
}

bool tensor_quantize_symmetric(const tensor_storage_ptr &src, int bits,
                               tensor_storage_ptr *values,
                               tensor_storage_ptr *scale,
                               tensor_error *error) {
    if (!src) {
        fail(error, "tensor.shape", "cannot quantize an empty tensor");
        return false;
    }
    if (bits < 2 || bits > 8) {
        fail(error, "tensor.invalid_value",
             "symmetric quantization bits must be in 2..8");
        return false;
    }
    tensor_storage_ptr source = src;
    if (!source->is_contiguous()) {
        source = tensor_contiguous_copy(src, error);
        if (!source)
            return false;
    }
    if (source->dtype == TENSOR_F16 || source->dtype == TENSOR_BF16) {
        /* Half precision tensors are widened once so the f32 SIMD scan and
         * encode kernels apply. */
        source = tensor_astype_copy(source, TENSOR_F32, error);
        if (!source)
            return false;
    }
    const std::size_t count = source->count();
    const int qmax = (1 << (bits - 1)) - 1;
    double maximum = 0.0;
    const bool is_f64 = source->dtype == TENSOR_F64;
    const bool is_f32 = source->dtype == TENSOR_F32;
    const double *pf64 = nullptr;
    const float *pf32 = nullptr;
    if (is_f64) {
        pf64 = reinterpret_cast<const double *>(
            source->host_bytes() + source->offset);
        maximum = tensor_simd_max_abs_f64(pf64, count);
    } else if (is_f32) {
        pf32 = reinterpret_cast<const float *>(
            source->host_bytes() + source->offset);
        maximum = tensor_simd_max_abs_f32(pf32, count);
    } else {
        for (std::size_t i = 0; i < count; ++i) {
            const double magnitude =
                std::fabs(tensor_read_double(*source, i));
            if (magnitude > maximum)
                maximum = magnitude;
        }
    }
    const double scale_value =
        maximum == 0.0 ? 1.0 : maximum / static_cast<double>(qmax);
    tensor_storage_ptr q =
        tensor_new_storage(TENSOR_I8, source->shape, error);
    if (!q)
        return false;
    std::int8_t *codes = reinterpret_cast<std::int8_t *>(q->host_bytes());
    auto encode = [scale_value, qmax](double value) {
        long long code = static_cast<long long>(
            std::llround(value / scale_value));
        if (code > qmax)
            code = qmax;
        if (code < -qmax)
            code = -qmax;
        return static_cast<std::int8_t>(code);
    };
    if (is_f64) {
        tensor_simd_quantize_i8_f64(pf64, codes, count, scale_value, qmax);
    } else if (is_f32) {
        tensor_simd_quantize_i8_f32(pf32, codes, count, scale_value, qmax);
    } else {
        for (std::size_t i = 0; i < count; ++i) {
            if (!tensor_write_int64(
                    *q, i, encode(tensor_read_double(*source, i)), error))
                return false;
        }
    }
    tensor_storage_ptr s = tensor_new_storage(TENSOR_F64, {1}, error);
    if (!s)
        return false;
    if (!tensor_write_double(*s, 0, scale_value, error))
        return false;
    *values = std::move(q);
    *scale = std::move(s);
    return true;
}

bool tensor_quantize_symmetric_axis(const tensor_storage_ptr &src,
                                    std::size_t dim, int bits,
                                    tensor_storage_ptr *values,
                                    tensor_storage_ptr *scale,
                                    tensor_error *error) {
    if (!src) {
        fail(error, "tensor.shape", "cannot quantize an empty tensor");
        return false;
    }
    if (bits < 2 || bits > 8) {
        fail(error, "tensor.invalid_value",
             "symmetric quantization bits must be in 2..8");
        return false;
    }
    if (dim >= src->rank()) {
        fail(error, "tensor.rank", "quantize axis is out of range");
        return false;
    }
    tensor_storage_ptr source = src;
    if (!source->is_contiguous()) {
        source = tensor_contiguous_copy(src, error);
        if (!source)
            return false;
    }
    if (source->dtype == TENSOR_F16 || source->dtype == TENSOR_BF16) {
        source = tensor_astype_copy(source, TENSOR_F32, error);
        if (!source)
            return false;
    }
    const std::size_t axis = source->shape[dim];
    std::size_t inner = 1;
    std::size_t outer = 1;
    if (!product_size(source->shape, dim + 1, source->rank(), &inner) ||
        !product_size(source->shape, 0, dim, &outer)) {
        fail(error, "tensor.overflow", "quantize shape overflows");
        return false;
    }
    const int qmax = (1 << (bits - 1)) - 1;
    const bool is_f64 = source->dtype == TENSOR_F64;
    const bool is_f32 = source->dtype == TENSOR_F32;
    const double *pf64 = is_f64
        ? reinterpret_cast<const double *>(source->host_bytes() + source->offset)
        : nullptr;
    const float *pf32 = is_f32
        ? reinterpret_cast<const float *>(source->host_bytes() + source->offset)
        : nullptr;
    std::vector<double> maximum(axis, 0.0);
    if (is_f64) {
        if (inner == 1) {
            tensor_simd_max_abs_axis_f64(pf64, outer, axis, maximum.data());
        } else {
            for (std::size_t o = 0; o < outer; ++o) {
                const std::size_t base = o * axis * inner;
                for (std::size_t a = 0; a < axis; ++a) {
                    const std::size_t start = base + a * inner;
                    const double value =
                        tensor_simd_max_abs_f64(pf64 + start, inner);
                    if (value > maximum[a])
                        maximum[a] = value;
                }
            }
        }
    } else if (is_f32) {
        if (inner == 1) {
            tensor_simd_max_abs_axis_f32(pf32, outer, axis, maximum.data());
        } else {
            for (std::size_t o = 0; o < outer; ++o) {
                const std::size_t base = o * axis * inner;
                for (std::size_t a = 0; a < axis; ++a) {
                    const std::size_t start = base + a * inner;
                    const double value =
                        tensor_simd_max_abs_f32(pf32 + start, inner);
                    if (value > maximum[a])
                        maximum[a] = value;
                }
            }
        }
    } else {
        for (std::size_t o = 0; o < outer; ++o) {
            const std::size_t base = o * axis * inner;
            for (std::size_t a = 0; a < axis; ++a) {
                const std::size_t start = base + a * inner;
                for (std::size_t i = 0; i < inner; ++i) {
                    const double magnitude =
                        std::fabs(tensor_read_double(*source, start + i));
                    if (magnitude > maximum[a])
                        maximum[a] = magnitude;
                }
            }
        }
    }
    std::vector<double> scales(axis, 1.0);
    for (std::size_t a = 0; a < axis; ++a) {
        if (maximum[a] != 0.0)
            scales[a] = maximum[a] / static_cast<double>(qmax);
    }
    tensor_storage_ptr q =
        tensor_new_storage(TENSOR_I8, source->shape, error);
    if (!q)
        return false;
    std::int8_t *codes = reinterpret_cast<std::int8_t *>(q->host_bytes());
    auto encode_at = [&scales, qmax](double value, std::size_t a) {
        long long code = static_cast<long long>(
            std::llround(value / scales[a]));
        if (code > qmax)
            code = qmax;
        if (code < -qmax)
            code = -qmax;
        return static_cast<std::int8_t>(code);
    };
    if (is_f64) {
        if (inner == 1) {
            tensor_simd_quantize_i8_axis_f64(
                pf64, codes, outer, axis, scales.data(), qmax);
        } else {
            for (std::size_t o = 0; o < outer; ++o) {
                const std::size_t base = o * axis * inner;
                for (std::size_t a = 0; a < axis; ++a) {
                    const std::size_t start = base + a * inner;
                    tensor_simd_quantize_i8_f64(
                        pf64 + start, codes + start, inner, scales[a], qmax);
                }
            }
        }
    } else if (is_f32) {
        if (inner == 1) {
            tensor_simd_quantize_i8_axis_f32(
                pf32, codes, outer, axis, scales.data(), qmax);
        } else {
            for (std::size_t o = 0; o < outer; ++o) {
                const std::size_t base = o * axis * inner;
                for (std::size_t a = 0; a < axis; ++a) {
                    const std::size_t start = base + a * inner;
                    tensor_simd_quantize_i8_f32(
                        pf32 + start, codes + start, inner, scales[a], qmax);
                }
            }
        }
    } else {
        for (std::size_t o = 0; o < outer; ++o) {
            const std::size_t base = o * axis * inner;
            for (std::size_t a = 0; a < axis; ++a) {
                const std::size_t start = base + a * inner;
                for (std::size_t i = 0; i < inner; ++i) {
                    if (!tensor_write_int64(
                            *q, start + i,
                            encode_at(
                                tensor_read_double(*source, start + i), a),
                            error))
                        return false;
                }
            }
        }
    }
    tensor_storage_ptr s = tensor_new_storage(TENSOR_F64, {axis}, error);
    if (!s)
        return false;
    for (std::size_t a = 0; a < axis; ++a) {
        if (!tensor_write_double(*s, a, scales[a], error))
            return false;
    }
    *values = std::move(q);
    *scale = std::move(s);
    return true;
}

bool tensor_dequantize_symmetric(const tensor_storage_ptr &values,
                                 const tensor_storage_ptr &scale, int dim,
                                 tensor_dtype dtype, tensor_storage_ptr *out,
                                 tensor_error *error) {
    if (!values || !scale) {
        fail(error, "tensor.shape", "cannot dequantize an empty tensor");
        return false;
    }
    if (dtype != TENSOR_F32 && dtype != TENSOR_F64) {
        fail(error, "tensor.unsupported_dtype",
             "dequantize output dtype must be f32 or f64");
        return false;
    }
    tensor_storage_ptr source = values;
    if (!source->is_contiguous()) {
        source = tensor_contiguous_copy(values, error);
        if (!source)
            return false;
    }
    tensor_storage_ptr scales = scale;
    if (!scales->is_contiguous()) {
        scales = tensor_contiguous_copy(scale, error);
        if (!scales)
            return false;
    }
    const std::size_t count = source->count();
    const bool scalar = scales->count() == 1;
    std::size_t axis = 1;
    std::size_t inner = 1;
    std::size_t outer = 1;
    if (!scalar) {
        if (dim < 0 || static_cast<std::size_t>(dim) >= source->rank()) {
            fail(error, "tensor.rank", "dequantize axis is out of range");
            return false;
        }
        axis = source->shape[static_cast<std::size_t>(dim)];
        if (scales->count() != axis) {
            fail(error, "tensor.shape_mismatch",
                 "dequantize scale length does not match axis");
            return false;
        }
        if (!product_size(source->shape, static_cast<std::size_t>(dim) + 1,
                          source->rank(), &inner) ||
            !product_size(source->shape, 0,
                          static_cast<std::size_t>(dim), &outer)) {
            fail(error, "tensor.overflow", "dequantize shape overflows");
            return false;
        }
    }
    tensor_storage_ptr dst =
        tensor_new_storage(dtype, source->shape, error);
    if (!dst)
        return false;
    const double *scale_ptr = reinterpret_cast<const double *>(
        scales->host_bytes() + scales->offset);
    auto factor_at = [&](std::size_t i) {
        return scalar ? scale_ptr[0] : scale_ptr[(i / inner) % axis];
    };
    const bool values_i8 = source->dtype == TENSOR_I8;
    const bool values_i32 = source->dtype == TENSOR_I32;
    if (values_i8) {
        const std::int8_t *p = reinterpret_cast<const std::int8_t *>(
            source->host_bytes() + source->offset);
        if (dtype == TENSOR_F64) {
            double *q = reinterpret_cast<double *>(dst->host_bytes());
            if (scalar) {
                tensor_simd_dequantize_i8_f64(p, q, count, scale_ptr[0]);
            } else if (inner == 1) {
                tensor_simd_dequantize_axis_i8_f64(
                    p, q, outer, axis, scale_ptr);
            } else {
                for (std::size_t o = 0; o < outer; ++o) {
                    const std::size_t base = o * axis * inner;
                    for (std::size_t a = 0; a < axis; ++a) {
                        const std::size_t start = base + a * inner;
                        tensor_simd_dequantize_i8_f64(
                            p + start, q + start, inner, scale_ptr[a]);
                    }
                }
            }
        } else {
            float *q = reinterpret_cast<float *>(dst->host_bytes());
            if (scalar) {
                tensor_simd_dequantize_i8_f32(p, q, count, scale_ptr[0]);
            } else if (inner == 1) {
                tensor_simd_dequantize_axis_i8_f32(
                    p, q, outer, axis, scale_ptr);
            } else {
                for (std::size_t o = 0; o < outer; ++o) {
                    const std::size_t base = o * axis * inner;
                    for (std::size_t a = 0; a < axis; ++a) {
                        const std::size_t start = base + a * inner;
                        tensor_simd_dequantize_i8_f32(
                            p + start, q + start, inner, scale_ptr[a]);
                    }
                }
            }
        }
    } else if (values_i32) {
        const std::int32_t *p = reinterpret_cast<const std::int32_t *>(
            source->host_bytes() + source->offset);
        if (dtype == TENSOR_F64) {
            double *q = reinterpret_cast<double *>(dst->host_bytes());
            if (scalar) {
                tensor_simd_dequantize_i32_f64(p, q, count, scale_ptr[0]);
            } else if (inner == 1) {
                tensor_simd_dequantize_axis_i32_f64(
                    p, q, outer, axis, scale_ptr);
            } else {
                for (std::size_t o = 0; o < outer; ++o) {
                    const std::size_t base = o * axis * inner;
                    for (std::size_t a = 0; a < axis; ++a) {
                        const std::size_t start = base + a * inner;
                        tensor_simd_dequantize_i32_f64(
                            p + start, q + start, inner, scale_ptr[a]);
                    }
                }
            }
        } else {
            float *q = reinterpret_cast<float *>(dst->host_bytes());
            if (scalar) {
                tensor_simd_dequantize_i32_f32(p, q, count, scale_ptr[0]);
            } else if (inner == 1) {
                tensor_simd_dequantize_axis_i32_f32(
                    p, q, outer, axis, scale_ptr);
            } else {
                for (std::size_t o = 0; o < outer; ++o) {
                    const std::size_t base = o * axis * inner;
                    for (std::size_t a = 0; a < axis; ++a) {
                        const std::size_t start = base + a * inner;
                        tensor_simd_dequantize_i32_f32(
                            p + start, q + start, inner, scale_ptr[a]);
                    }
                }
            }
        }
    } else {
        for (std::size_t i = 0; i < count; ++i) {
            const double value = tensor_read_double(*source, i) * factor_at(i);
            if (!tensor_write_double(*dst, i, value, error))
                return false;
        }
    }
    *out = std::move(dst);
    return true;
}

bool tensor_unfold2d(const tensor_storage_ptr &src, std::size_t kernel_h,
                     std::size_t kernel_w, std::size_t stride_h,
                     std::size_t stride_w, std::size_t padding,
                     std::size_t dilation, tensor_storage_ptr *out,
                     tensor_error *error) {
    if (!src || src->rank() != 4) {
        fail(error, "tensor.rank", "unfold2d requires a rank-4 tensor");
        return false;
    }
    if (kernel_h == 0 || kernel_w == 0 || stride_h == 0 || stride_w == 0 ||
        dilation == 0) {
        fail(error, "tensor.invalid_value",
             "unfold2d requires positive kernel/stride/dilation");
        return false;
    }
    const std::size_t batches = src->shape[0];
    const std::size_t channels = src->shape[1];
    const std::size_t height = src->shape[2];
    const std::size_t width = src->shape[3];
    const std::size_t padded_h = height + 2 * padding;
    const std::size_t padded_w = width + 2 * padding;
    const std::size_t span_h = dilation * (kernel_h - 1) + 1;
    const std::size_t span_w = dilation * (kernel_w - 1) + 1;
    if (padded_h < span_h || padded_w < span_w) {
        fail(error, "tensor.shape_mismatch", "unfold2d output shape is empty");
        return false;
    }
    const std::size_t out_h = (padded_h - span_h) / stride_h + 1;
    const std::size_t out_w = (padded_w - span_w) / stride_w + 1;
    tensor_storage_ptr source = src;
    if (!source->is_contiguous()) {
        source = tensor_contiguous_copy(src, error);
        if (!source)
            return false;
    }
    const std::size_t rows = channels * kernel_h * kernel_w;
    const std::size_t columns = out_h * out_w;
    tensor_storage_ptr dst = tensor_new_storage(
        source->dtype, {batches, rows, columns}, error);
    if (!dst)
        return false;
    const std::size_t itemsize = source->itemsize();
    const unsigned char *src_bytes = source->host_bytes() + source->offset;
    unsigned char *dst_bytes = dst->host_bytes();
    const long long out_w_limit = static_cast<long long>(out_w);
    const long long width_limit = static_cast<long long>(width);
    auto clamp_index = [](long long value, long long limit) -> std::size_t {
        if (value <= 0)
            return 0;
        if (value >= limit)
            return static_cast<std::size_t>(limit);
        return static_cast<std::size_t>(value);
    };
    for (std::size_t n = 0; n < batches; ++n) {
        for (std::size_t c = 0; c < channels; ++c) {
            const unsigned char *plane = src_bytes +
                (n * channels + c) * height * width * itemsize;
            for (std::size_t kh = 0; kh < kernel_h; ++kh) {
                for (std::size_t kw = 0; kw < kernel_w; ++kw) {
                    const std::size_t row =
                        (c * kernel_h + kh) * kernel_w + kw;
                    unsigned char *row_base =
                        dst_bytes + (n * rows + row) * columns * itemsize;
                    const long long column_offset =
                        static_cast<long long>(kw * dilation) -
                        static_cast<long long>(padding);
                    for (std::size_t oh = 0; oh < out_h; ++oh) {
                        const long long ih = static_cast<long long>(
                            oh * stride_h + kh * dilation) -
                            static_cast<long long>(padding);
                        unsigned char *out_line =
                            row_base + (oh * out_w) * itemsize;
                        if (ih < 0 ||
                            static_cast<std::size_t>(ih) >= height) {
                            std::memset(out_line, 0, out_w * itemsize);
                            continue;
                        }
                        const unsigned char *src_line =
                            plane + static_cast<std::size_t>(ih) * width *
                                        itemsize;
                        if (stride_w == 1) {
                            const std::size_t start = clamp_index(
                                -column_offset, out_w_limit);
                            const std::size_t end = clamp_index(
                                width_limit - column_offset, out_w_limit);
                            if (start > 0)
                                std::memset(out_line, 0,
                                            start * itemsize);
                            if (end > start) {
                                const std::size_t source_column =
                                    static_cast<std::size_t>(
                                        static_cast<long long>(start) +
                                        column_offset);
                                std::memcpy(
                                    out_line + start * itemsize,
                                    src_line + source_column * itemsize,
                                    (end - start) * itemsize);
                            }
                            if (end < out_w)
                                std::memset(out_line + end * itemsize, 0,
                                            (out_w - end) * itemsize);
                            continue;
                        }
                        for (std::size_t ow = 0; ow < out_w; ++ow) {
                            const long long iw = static_cast<long long>(
                                ow * stride_w + kw * dilation) -
                                static_cast<long long>(padding);
                            unsigned char *target =
                                out_line + ow * itemsize;
                            if (iw >= 0 &&
                                static_cast<std::size_t>(iw) < width) {
                                std::memcpy(
                                    target,
                                    src_line +
                                        static_cast<std::size_t>(iw) *
                                            itemsize,
                                    itemsize);
                            } else {
                                std::memset(target, 0, itemsize);
                            }
                        }
                    }
                }
            }
        }
    }
    *out = std::move(dst);
    return true;
}

bool tensor_matmul_i8_scaled(const tensor_storage_ptr &a,
                             const tensor_storage_ptr &b,
                             const tensor_storage_ptr &scale, int dim,
                             const tensor_storage_ptr &bias,
                             tensor_dtype dtype, tensor_storage_ptr *out,
                             tensor_error *error) {
    if (!a || !b || !scale) {
        fail(error, "tensor.shape", "matmul_i8_scaled requires operands");
        return false;
    }
    if (a->rank() != 2 || b->rank() != 2) {
        fail(error, "tensor.rank", "matmul_i8_scaled requires rank-2 operands");
        return false;
    }
    if (a->dtype != TENSOR_I8 || b->dtype != TENSOR_I8) {
        fail(error, "tensor.dtype_mismatch",
             "matmul_i8_scaled requires i8 operands");
        return false;
    }
    if (a->shape[1] != b->shape[0]) {
        fail(error, "tensor.shape_mismatch",
             "matmul_i8_scaled inner dimensions do not match");
        return false;
    }
    if (dtype != TENSOR_F32 && dtype != TENSOR_F64) {
        fail(error, "tensor.unsupported_dtype",
             "matmul_i8_scaled output dtype must be f32 or f64");
        return false;
    }
    if (dim != 0 && dim != 1) {
        fail(error, "tensor.rank", "matmul_i8_scaled axis must be 0 or 1");
        return false;
    }
    const std::size_t m = a->shape[0];
    const std::size_t k = a->shape[1];
    const std::size_t n = b->shape[1];
    const std::size_t axis_len = dim == 0 ? m : n;
    tensor_storage_ptr scales = scale;
    if (!scales->is_contiguous()) {
        scales = tensor_contiguous_copy(scale, error);
        if (!scales)
            return false;
    }
    const bool scalar_scale = scales->count() == 1;
    if (!scalar_scale && scales->count() != axis_len) {
        fail(error, "tensor.shape_mismatch",
             "matmul_i8_scaled scale length does not match axis");
        return false;
    }
    if (bias) {
        if (bias->rank() != 1 || bias->count() != axis_len) {
            fail(error, "tensor.shape_mismatch",
                 "matmul_i8_scaled bias length does not match axis");
            return false;
        }
    }
    tensor_storage_ptr left = a;
    tensor_storage_ptr right = b;
    if (!left->is_contiguous()) {
        left = tensor_contiguous_copy(a, error);
        if (!left)
            return false;
    }
    if (!right->is_contiguous()) {
        right = tensor_contiguous_copy(b, error);
        if (!right)
            return false;
    }
    const std::int8_t *lp = reinterpret_cast<const std::int8_t *>(
        left->host_bytes() + left->offset);
    const std::int8_t *rp = reinterpret_cast<const std::int8_t *>(
        right->host_bytes() + right->offset);
    tensor_storage_ptr dst = tensor_new_storage(dtype, {m, n}, error);
    if (!dst)
        return false;
    if (m == 0 || n == 0) {
        *out = std::move(dst);
        return true;
    }
    std::vector<double> scale_values(axis_len, 0.0);
    if (scalar_scale) {
        const double value = tensor_read_double(*scales, 0);
        std::fill(scale_values.begin(), scale_values.end(), value);
    } else {
        for (std::size_t i = 0; i < axis_len; ++i)
            scale_values[i] = tensor_read_double(*scales, i);
    }
    const bool has_bias = bias != nullptr;
    std::vector<double> bias_values(axis_len, 0.0);
    if (has_bias) {
        for (std::size_t i = 0; i < axis_len; ++i)
            bias_values[i] = tensor_read_double(*bias, i);
    }
    const bool column_scale = dim == 1;
    const double *bias_ptr = has_bias ? bias_values.data() : nullptr;
    if (dtype == TENSOR_F64) {
        double *target = reinterpret_cast<double *>(dst->host_bytes());
        tensor_simd_matmul_i8_scaled_f64(
            lp, rp, target, m, k, n, scale_values.data(), bias_ptr,
            column_scale);
    } else {
        float *target = reinterpret_cast<float *>(dst->host_bytes());
        tensor_simd_matmul_i8_scaled_f32(
            lp, rp, target, m, k, n, scale_values.data(), bias_ptr,
            column_scale);
    }
    *out = std::move(dst);
    return true;
}

bool tensor_conv2d_i8_scaled(const tensor_storage_ptr &x,
                             const tensor_storage_ptr &weight,
                             const tensor_storage_ptr &scale,
                             std::size_t stride, std::size_t padding,
                             std::size_t dilation, std::size_t groups,
                             const tensor_storage_ptr &bias,
                             tensor_dtype dtype, tensor_storage_ptr *out,
                             tensor_error *error) {
    if (!x || !weight || !scale) {
        fail(error, "tensor.shape", "conv2d_i8_scaled requires operands");
        return false;
    }
    if (x->rank() != 4 || weight->rank() != 4) {
        fail(error, "tensor.rank",
             "conv2d_i8_scaled requires rank-4 operands");
        return false;
    }
    if (x->dtype != TENSOR_I8 || weight->dtype != TENSOR_I8) {
        fail(error, "tensor.dtype_mismatch",
             "conv2d_i8_scaled requires i8 operands");
        return false;
    }
    if (dtype != TENSOR_F32 && dtype != TENSOR_F64) {
        fail(error, "tensor.unsupported_dtype",
             "conv2d_i8_scaled output dtype must be f32 or f64");
        return false;
    }
    if (stride == 0 || dilation == 0 || groups == 0) {
        fail(error, "tensor.invalid_value",
             "conv2d_i8_scaled requires positive stride/dilation/groups");
        return false;
    }
    const std::size_t batches = x->shape[0];
    const std::size_t in_channels = x->shape[1];
    const std::size_t height = x->shape[2];
    const std::size_t width = x->shape[3];
    const std::size_t out_channels = weight->shape[0];
    if (in_channels % groups != 0 || out_channels % groups != 0 ||
        weight->shape[1] != in_channels / groups) {
        fail(error, "tensor.shape_mismatch",
             "conv2d_i8_scaled channel/group mismatch");
        return false;
    }
    const std::size_t kernel_h = weight->shape[2];
    const std::size_t kernel_w = weight->shape[3];
    if (kernel_h == 0 || kernel_w == 0) {
        fail(error, "tensor.invalid_value",
             "conv2d_i8_scaled requires positive kernel");
        return false;
    }
    const std::size_t padded_h = height + 2 * padding;
    const std::size_t padded_w = width + 2 * padding;
    const std::size_t span_h = dilation * (kernel_h - 1) + 1;
    const std::size_t span_w = dilation * (kernel_w - 1) + 1;
    if (padded_h < span_h || padded_w < span_w) {
        fail(error, "tensor.shape_mismatch",
             "conv2d_i8_scaled output shape is empty");
        return false;
    }
    const std::size_t out_h = (padded_h - span_h) / stride + 1;
    const std::size_t out_w = (padded_w - span_w) / stride + 1;
    tensor_storage_ptr scales = scale;
    if (!scales->is_contiguous()) {
        scales = tensor_contiguous_copy(scale, error);
        if (!scales)
            return false;
    }
    const bool scalar_scale = scales->count() == 1;
    if (!scalar_scale && scales->count() != out_channels) {
        fail(error, "tensor.shape_mismatch",
             "conv2d_i8_scaled scale length does not match output channels");
        return false;
    }
    if (bias && (bias->rank() != 1 || bias->count() != out_channels)) {
        fail(error, "tensor.shape_mismatch",
             "conv2d_i8_scaled bias length does not match output channels");
        return false;
    }
    tensor_storage_ptr source = x;
    if (!source->is_contiguous()) {
        source = tensor_contiguous_copy(x, error);
        if (!source)
            return false;
    }
    tensor_storage_ptr weights = weight;
    if (!weights->is_contiguous()) {
        weights = tensor_contiguous_copy(weight, error);
        if (!weights)
            return false;
    }
    tensor_storage_ptr dst = tensor_new_storage(
        dtype, {batches, out_channels, out_h, out_w}, error);
    if (!dst)
        return false;
    if (batches == 0 || out_channels == 0) {
        *out = std::move(dst);
        return true;
    }
    std::vector<double> scale_values(out_channels, 0.0);
    if (scalar_scale) {
        const double value = tensor_read_double(*scales, 0);
        std::fill(scale_values.begin(), scale_values.end(), value);
    } else {
        for (std::size_t i = 0; i < out_channels; ++i)
            scale_values[i] = tensor_read_double(*scales, i);
    }
    const bool has_bias = bias != nullptr;
    std::vector<double> bias_values(out_channels, 0.0);
    if (has_bias) {
        for (std::size_t i = 0; i < out_channels; ++i)
            bias_values[i] = tensor_read_double(*bias, i);
    }
    const std::int8_t *xp = reinterpret_cast<const std::int8_t *>(
        source->host_bytes() + source->offset);
    const std::int8_t *wp = reinterpret_cast<const std::int8_t *>(
        weights->host_bytes() + weights->offset);
    const std::size_t in_per_group = in_channels / groups;
    const std::size_t out_per_group = out_channels / groups;
    const std::size_t kernel_flat = in_per_group * kernel_h * kernel_w;
    const std::size_t positions = out_h * out_w;
    const std::size_t input_plane = height * width;
    const bool depthwise =
        stride == 1 && in_per_group == 1 && out_per_group == 1;
    if (depthwise) {
        const double *bias_ptr = has_bias ? bias_values.data() : nullptr;
        if (dtype == TENSOR_F64) {
            tensor_simd_depthwise_conv_i8_scaled_f64(
                xp, wp, reinterpret_cast<double *>(dst->host_bytes()), batches,
                out_channels, height, width, kernel_h, kernel_w, padding,
                dilation, out_h, out_w, scale_values.data(), bias_ptr);
        } else {
            tensor_simd_depthwise_conv_i8_scaled_f32(
                xp, wp, reinterpret_cast<float *>(dst->host_bytes()), batches,
                out_channels, height, width, kernel_h, kernel_w, padding,
                dilation, out_h, out_w, scale_values.data(), bias_ptr);
        }
        *out = std::move(dst);
        return true;
    }
    const bool pointwise =
        kernel_h == 1 && kernel_w == 1 && stride == 1 && padding == 0 &&
        dilation == 1;
    std::vector<std::int8_t> patch_buffer(
        pointwise ? 0 : kernel_flat * positions, 0);
    auto clamp_index = [](long long value, long long limit) -> std::size_t {
        if (value <= 0)
            return 0;
        if (value >= limit)
            return static_cast<std::size_t>(limit);
        return static_cast<std::size_t>(value);
    };
    auto prepare_patch = [&](std::size_t n, std::size_t g)
        -> const std::int8_t * {
        if (pointwise) {
            return xp + (n * in_channels + g * in_per_group) * positions;
        }
        std::size_t row = 0;
        for (std::size_t ic = 0; ic < in_per_group; ++ic) {
            const std::int8_t *plane = xp +
                (n * in_channels + g * in_per_group + ic) * input_plane;
            for (std::size_t kh = 0; kh < kernel_h; ++kh) {
                const long long row_base =
                    static_cast<long long>(kh * dilation) -
                    static_cast<long long>(padding);
                for (std::size_t kw = 0; kw < kernel_w; ++kw) {
                    const long long column_offset =
                        static_cast<long long>(kw * dilation) -
                        static_cast<long long>(padding);
                    std::int8_t *out_row =
                        patch_buffer.data() + row * positions;
                    ++row;
                    for (std::size_t oh = 0; oh < out_h; ++oh) {
                        const long long ih =
                            static_cast<long long>(oh * stride) + row_base;
                        std::int8_t *out_line = out_row + oh * out_w;
                        if (ih < 0 ||
                            static_cast<std::size_t>(ih) >= height) {
                            std::memset(out_line, 0, out_w);
                            continue;
                        }
                        const std::int8_t *src_line =
                            plane + static_cast<std::size_t>(ih) * width;
                        if (stride == 1) {
                            const long long limit_w =
                                static_cast<long long>(out_w);
                            const long long width_limit =
                                static_cast<long long>(width);
                            const std::size_t start = clamp_index(
                                -column_offset, limit_w);
                            const std::size_t end = clamp_index(
                                width_limit - column_offset, limit_w);
                            if (start > 0)
                                std::memset(out_line, 0, start);
                            if (end > start) {
                                const std::size_t source_column =
                                    static_cast<std::size_t>(
                                        static_cast<long long>(start) +
                                        column_offset);
                                std::memcpy(out_line + start,
                                            src_line + source_column,
                                            end - start);
                            }
                            if (end < out_w)
                                std::memset(out_line + end, 0,
                                            out_w - end);
                            continue;
                        }
                        for (std::size_t ow = 0; ow < out_w; ++ow) {
                            const long long iw = static_cast<long long>(
                                ow * stride) + column_offset;
                            if (iw >= 0 &&
                                static_cast<std::size_t>(iw) < width) {
                                out_line[ow] = src_line[
                                    static_cast<std::size_t>(iw)];
                            } else {
                                out_line[ow] = 0;
                            }
                        }
                    }
                }
            }
        }
        return patch_buffer.data();
    };
    for (std::size_t n = 0; n < batches; ++n) {
        for (std::size_t g = 0; g < groups; ++g) {
            const std::int8_t *bp = prepare_patch(n, g);
            const std::int8_t *ap =
                wp + (g * out_per_group) * kernel_flat;
            const double *sp =
                scale_values.data() + g * out_per_group;
            const double *bias_ptr = has_bias
                ? bias_values.data() + g * out_per_group
                : nullptr;
            const std::size_t output_offset =
                (n * out_channels + g * out_per_group) * positions;
            if (dtype == TENSOR_F64) {
                double *target =
                    reinterpret_cast<double *>(dst->host_bytes()) + output_offset;
                tensor_simd_matmul_i8_scaled_f64(
                    ap, bp, target, out_per_group, kernel_flat, positions, sp,
                    bias_ptr, false);
            } else {
                float *target =
                    reinterpret_cast<float *>(dst->host_bytes()) + output_offset;
                tensor_simd_matmul_i8_scaled_f32(
                    ap, bp, target, out_per_group, kernel_flat, positions, sp,
                    bias_ptr, false);
            }
        }
    }
    *out = std::move(dst);
    return true;
}
