#include "tensor_simd.h"
#include "tensor.h"
#include "tensor_kernels.h"
#include "tensor_parallel.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <vector>

#ifndef SKI_SIMD
#define SKI_SIMD 0
#endif

#if SKI_SIMD && (defined(__x86_64__) || defined(_M_X64)) && \
    (defined(__GNUC__) || defined(__clang__))
#define SKI_TENSOR_AVX2 1
#include <immintrin.h>
#define SKI_AVX2_TARGET __attribute__((target("avx2")))
#define SKI_AVX2_F16C_TARGET __attribute__((target("avx2,f16c")))
#define SKI_AVX2_F16C_FMA_TARGET __attribute__((target("avx2,f16c,fma")))
#define SKI_AVX2_FMA_TARGET __attribute__((target("avx2,fma")))
#else
#define SKI_TENSOR_AVX2 0
#define SKI_AVX2_TARGET
#endif

/* NEON is baseline on AArch64, so no target attribute or runtime probe is
 * needed.  SKI_TEST_NEON_ON_X86 exists so the NEON kernels can be exercised
 * on x86 through SIMDe's arm_neon.h emulation. */
#if (SKI_SIMD && defined(__aarch64__)) || defined(SKI_TEST_NEON_ON_X86)
#define SKI_TENSOR_NEON 1
#include <arm_neon.h>
#else
#define SKI_TENSOR_NEON 0
#endif

#define SKI_TENSOR_SIMD (SKI_TENSOR_AVX2 || SKI_TENSOR_NEON)

namespace {

template <typename T>
bool binary_integer_scalar(const T *a, const T *b, T *out,
                           std::size_t count, int op, int minimum,
                           int maximum) {    for (std::size_t i = 0; i < count; ++i) {
        const int left = static_cast<int>(a[i]);
        const int right = static_cast<int>(b[i]);
        int result = 0;
        switch (static_cast<tensor_binary_kind>(op)) {
            case TENSOR_ADD:
                result = left + right;
                break;
            case TENSOR_SUB:
                result = left - right;
                break;
            case TENSOR_MUL:
                result = left * right;
                break;
            default:
                return false;
        }
        if (result < minimum || result > maximum)
            return false;
        out[i] = static_cast<T>(result);
    }
    return true;
}

template <typename T>
void unary_scalar(const T *a, T *out, std::size_t count, int op) {
    const bool absolute =
        static_cast<tensor_unary_op>(op) == TENSOR_UNARY_ABS;
    for (std::size_t i = 0; i < count; ++i) {
        out[i] = absolute ? static_cast<T>(std::fabs(a[i]))
                          : static_cast<T>(std::sqrt(a[i]));
    }
}

template <typename T>
void clamp_scalar(const T *a, T *out, std::size_t count, bool has_min,
                  T min_value, bool has_max, T max_value) {
    for (std::size_t i = 0; i < count; ++i) {
        T value = a[i];
        if (has_min && value < min_value)
            value = min_value;
        if (has_max && value > max_value)
            value = max_value;
        out[i] = value;
    }
}

/* T2 elementwise math helpers.  Intermediates are computed in double and
 * cast back to T, matching the scalar tensor_math_unary/binary paths. */
template <typename T>
void math_unary_scalar(const T *a, T *out, std::size_t count, int op) {
    for (std::size_t i = 0; i < count; ++i) {
        const double value = static_cast<double>(a[i]);
        double result = value;
        switch (static_cast<tensor_math_unary_op>(op)) {
            case TENSOR_MATH_FLOOR: result = std::floor(value); break;
            case TENSOR_MATH_CEIL: result = std::ceil(value); break;
            case TENSOR_MATH_ROUND: result = std::round(value); break;
            case TENSOR_MATH_TRUNC: result = std::trunc(value); break;
            case TENSOR_MATH_SIGN:
                result = std::isnan(value)
                             ? value
                             : (value > 0.0 ? 1.0
                                            : (value < 0.0 ? -1.0 : 0.0));
                break;
            case TENSOR_MATH_RECIPROCAL: result = 1.0 / value; break;
            case TENSOR_MATH_RSQRT: result = 1.0 / std::sqrt(value); break;
            case TENSOR_MATH_EXP2: result = std::exp2(value); break;
            case TENSOR_MATH_LOG2: result = std::log2(value); break;
            case TENSOR_MATH_LOG10: result = std::log10(value); break;
        }
        out[i] = static_cast<T>(result);
    }
}

template <typename T>
void math_binary_scalar(const T *a, const T *b, T *out, std::size_t count,
                        int op) {
    for (std::size_t i = 0; i < count; ++i) {
        const double left = static_cast<double>(a[i]);
        const double right = static_cast<double>(b[i]);
        double result = 0.0;
        switch (static_cast<tensor_math_binary_op>(op)) {
            case TENSOR_MATH_MINIMUM:
                result = (std::isnan(left) || std::isnan(right))
                             ? std::numeric_limits<double>::quiet_NaN()
                             : std::min(left, right);
                break;
            case TENSOR_MATH_MAXIMUM:
                result = (std::isnan(left) || std::isnan(right))
                             ? std::numeric_limits<double>::quiet_NaN()
                             : std::max(left, right);
                break;
            case TENSOR_MATH_FMOD: result = std::fmod(left, right); break;
            case TENSOR_MATH_REMAINDER:
                result = std::remainder(left, right);
                break;
        }
        out[i] = static_cast<T>(result);
    }
}

template <typename T>
void compare_scalar(const T *a, const T *b, unsigned char *out,
                    std::size_t count, int op) {
    for (std::size_t i = 0; i < count; ++i) {
        const T left = a[i];
        const T right = b[i];
        bool result = false;
        switch (static_cast<tensor_compare_op>(op)) {
            case TENSOR_CMP_EQ: result = left == right; break;
            case TENSOR_CMP_NE: result = left != right; break;
            case TENSOR_CMP_LT: result = left < right; break;
            case TENSOR_CMP_LE: result = left <= right; break;
            case TENSOR_CMP_GT: result = left > right; break;
            case TENSOR_CMP_GE: result = left >= right; break;
        }
        out[i] = result ? 1u : 0u;
    }
}

template <typename T>
void logical_binary_scalar(const T *a, const T *b, unsigned char *out,
                           std::size_t count, int op) {
    for (std::size_t i = 0; i < count; ++i) {
        const bool left = a[i] != static_cast<T>(0);
        const bool right = b[i] != static_cast<T>(0);
        const bool result =
            op == TENSOR_LOGICAL_AND ? (left && right) : (left || right);
        out[i] = result ? 1u : 0u;
    }
}

template <typename T>
void logical_not_scalar(const T *a, unsigned char *out, std::size_t count) {
    for (std::size_t i = 0; i < count; ++i)
        out[i] = a[i] != static_cast<T>(0) ? 0u : 1u;
}

template <typename T>
void fp_check_scalar(const T *a, unsigned char *out, std::size_t count,
                     int op) {
    for (std::size_t i = 0; i < count; ++i) {
        const double value = static_cast<double>(a[i]);
        bool result = false;
        switch (static_cast<tensor_fp_check_op>(op)) {
            case TENSOR_FP_ISNAN: result = std::isnan(value); break;
            case TENSOR_FP_ISINF: result = std::isinf(value); break;
            case TENSOR_FP_ISFINITE: result = std::isfinite(value); break;
        }
        out[i] = result ? 1u : 0u;
    }
}

template <typename T>
std::uint64_t count_nonzero_scalar(const T *a, std::size_t count) {
    std::uint64_t total = 0;
    for (std::size_t i = 0; i < count; ++i)
        if (a[i] != static_cast<T>(0))
            ++total;
    return total;
}

template <typename T>
void count_axis_scalar(const T *a, std::uint64_t *counts,
                       std::size_t outer, std::size_t axis,
                       std::size_t inner) {
    for (std::size_t o = 0; o < outer; ++o) {
        const T *slice = a + o * axis * inner;
        std::uint64_t *out = counts + o * inner;
        for (std::size_t j = 0; j < inner; ++j) {
            std::uint64_t total = 0;
            for (std::size_t k = 0; k < axis; ++k)
                if (slice[k * inner + j] != static_cast<T>(0))
                    ++total;
            out[j] = total;
        }
    }
}

inline bool checked_add_i64_simd(std::int64_t a, std::int64_t b,
                                 std::int64_t *out) {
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

inline bool checked_mul_i64_simd(std::int64_t a, std::int64_t b,
                                 std::int64_t *out) {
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
        } else if (b < std::numeric_limits<std::int64_t>::max() / a) {
            return false;
        }
    }
    *out = a * b;
    return true;
#endif
}

template <typename T>
bool scale_integer_scalar(const T *a, T *out, std::size_t count,
                          std::int64_t factor, int minimum, int maximum) {
    for (std::size_t i = 0; i < count; ++i) {
        std::int64_t product = 0;
        if (!checked_mul_i64_simd(static_cast<std::int64_t>(a[i]), factor,
                                  &product))
            return false;
        if (product < minimum || product > maximum)
            return false;
        out[i] = static_cast<T>(product);
    }
    return true;
}

template <typename DstT>
void depthwise_i8_scaled_pixel(const std::int8_t *plane,
                               const std::int8_t *weights,
                               std::size_t height, std::size_t width,
                               std::size_t kernel_h, std::size_t kernel_w,
                               std::size_t padding, std::size_t dilation,
                               std::size_t oh, std::size_t ow, DstT *target,
                               double scale, double bias, bool has_bias) {
    std::int32_t sum = 0;
    for (std::size_t kh = 0; kh < kernel_h; ++kh) {
        const long long ih = static_cast<long long>(oh) +
                             static_cast<long long>(kh * dilation) -
                             static_cast<long long>(padding);
        if (ih < 0 || static_cast<std::size_t>(ih) >= height)
            continue;
        const std::int8_t *src_row =
            plane + static_cast<std::size_t>(ih) * width;
        for (std::size_t kw = 0; kw < kernel_w; ++kw) {
            const long long iw = static_cast<long long>(ow) +
                                 static_cast<long long>(kw * dilation) -
                                 static_cast<long long>(padding);
            if (iw < 0 || static_cast<std::size_t>(iw) >= width)
                continue;
            sum += static_cast<std::int32_t>(src_row[iw]) *
                   static_cast<std::int32_t>(weights[kh * kernel_w + kw]);
        }
    }
    double value = static_cast<double>(sum) * scale;
    if (has_bias)
        value += bias;
    *target = static_cast<DstT>(value);
}

#if SKI_TENSOR_AVX2
bool avx2_available() {
    static const bool available = [] {
        __builtin_cpu_init();
        return __builtin_cpu_supports("avx2") != 0;
    }();
    return available;
}

bool f16c_available() {
    static const bool available = [] {
        __builtin_cpu_init();
        return __builtin_cpu_supports("f16c") != 0;
    }();
    return available;
}

bool fma_available() {
    static const bool available = [] {
        __builtin_cpu_init();
        return __builtin_cpu_supports("fma") != 0;
    }();
    return available;
}
#endif

#if SKI_TENSOR_AVX2
SKI_AVX2_TARGET void add_f32(const float *a, const float *b, float *out,
                               std::size_t count) {
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8)
        _mm256_storeu_ps(out + i,
                         _mm256_add_ps(_mm256_loadu_ps(a + i),
                                       _mm256_loadu_ps(b + i)));
    for (; i < count; ++i)
        out[i] = a[i] + b[i];
}

SKI_AVX2_TARGET void add_f64(const double *a, const double *b, double *out,
                               std::size_t count) {
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4)
        _mm256_storeu_pd(out + i,
                         _mm256_add_pd(_mm256_loadu_pd(a + i),
                                       _mm256_loadu_pd(b + i)));
    for (; i < count; ++i)
        out[i] = a[i] + b[i];
}

SKI_AVX2_TARGET void sub_f32(const float *a, const float *b, float *out,
                               std::size_t count) {
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8)
        _mm256_storeu_ps(out + i,
                         _mm256_sub_ps(_mm256_loadu_ps(a + i),
                                       _mm256_loadu_ps(b + i)));
    for (; i < count; ++i)
        out[i] = a[i] - b[i];
}

SKI_AVX2_TARGET void sub_f64(const double *a, const double *b, double *out,
                               std::size_t count) {
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4)
        _mm256_storeu_pd(out + i,
                         _mm256_sub_pd(_mm256_loadu_pd(a + i),
                                       _mm256_loadu_pd(b + i)));
    for (; i < count; ++i)
        out[i] = a[i] - b[i];
}

SKI_AVX2_TARGET void mul_f32(const float *a, const float *b, float *out,
                               std::size_t count) {
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8)
        _mm256_storeu_ps(out + i,
                         _mm256_mul_ps(_mm256_loadu_ps(a + i),
                                       _mm256_loadu_ps(b + i)));
    for (; i < count; ++i)
        out[i] = a[i] * b[i];
}

SKI_AVX2_TARGET void mul_f64(const double *a, const double *b, double *out,
                               std::size_t count) {
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4)
        _mm256_storeu_pd(out + i,
                         _mm256_mul_pd(_mm256_loadu_pd(a + i),
                                       _mm256_loadu_pd(b + i)));
    for (; i < count; ++i)
        out[i] = a[i] * b[i];
}

SKI_AVX2_TARGET void div_f32(const float *a, const float *b, float *out,
                               std::size_t count) {
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8)
        _mm256_storeu_ps(out + i,
                         _mm256_div_ps(_mm256_loadu_ps(a + i),
                                       _mm256_loadu_ps(b + i)));
    for (; i < count; ++i)
        out[i] = a[i] / b[i];
}

SKI_AVX2_TARGET void div_f64(const double *a, const double *b, double *out,
                               std::size_t count) {
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4)
        _mm256_storeu_pd(out + i,
                         _mm256_div_pd(_mm256_loadu_pd(a + i),
                                       _mm256_loadu_pd(b + i)));
    for (; i < count; ++i)
        out[i] = a[i] / b[i];
}

SKI_AVX2_TARGET void scale_f32(const float *a, float factor, float *out,
                                 std::size_t count) {
    const __m256 factor_vector = _mm256_set1_ps(factor);
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8)
        _mm256_storeu_ps(out + i,
                         _mm256_mul_ps(_mm256_loadu_ps(a + i), factor_vector));
    for (; i < count; ++i)
        out[i] = a[i] * factor;
}

SKI_AVX2_TARGET void scale_f64(const double *a, double factor, double *out,
                                 std::size_t count) {
    const __m256d factor_vector = _mm256_set1_pd(factor);
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4)
        _mm256_storeu_pd(out + i,
                         _mm256_mul_pd(_mm256_loadu_pd(a + i), factor_vector));
    for (; i < count; ++i)
        out[i] = a[i] * factor;
}

SKI_AVX2_TARGET void unary_f32(const float *a, float *out, std::size_t count,
                                int op) {
    const __m256 sign = _mm256_set1_ps(-0.0f);
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8) {
        const __m256 values = _mm256_loadu_ps(a + i);
        const __m256 result =
            static_cast<tensor_unary_op>(op) == TENSOR_UNARY_ABS
                ? _mm256_andnot_ps(sign, values)
                : _mm256_sqrt_ps(values);
        _mm256_storeu_ps(out + i, result);
    }
    for (; i < count; ++i)
        out[i] = static_cast<tensor_unary_op>(op) == TENSOR_UNARY_ABS
                     ? std::fabs(a[i])
                     : std::sqrt(a[i]);
}

SKI_AVX2_TARGET void unary_f64(const double *a, double *out,
                                std::size_t count, int op) {
    const __m256d sign = _mm256_set1_pd(-0.0);
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        const __m256d values = _mm256_loadu_pd(a + i);
        const __m256d result =
            static_cast<tensor_unary_op>(op) == TENSOR_UNARY_ABS
                ? _mm256_andnot_pd(sign, values)
                : _mm256_sqrt_pd(values);
        _mm256_storeu_pd(out + i, result);
    }
    for (; i < count; ++i)
        out[i] = static_cast<tensor_unary_op>(op) == TENSOR_UNARY_ABS
                     ? std::fabs(a[i])
                     : std::sqrt(a[i]);
}

SKI_AVX2_TARGET void clamp_f32(const float *a, float *out, std::size_t count,
                                bool has_min, float min_value, bool has_max,
                                float max_value) {
    const __m256 low = _mm256_set1_ps(min_value);
    const __m256 high = _mm256_set1_ps(max_value);
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8) {
        __m256 values = _mm256_loadu_ps(a + i);
        if (has_min) {
            /* Ordered compare keeps NaN unchanged, like the scalar loop. */
            const __m256 mask =
                _mm256_cmp_ps(values, low, _CMP_LT_OQ);
            values = _mm256_blendv_ps(values, low, mask);
        }
        if (has_max) {
            const __m256 mask =
                _mm256_cmp_ps(values, high, _CMP_GT_OQ);
            values = _mm256_blendv_ps(values, high, mask);
        }
        _mm256_storeu_ps(out + i, values);
    }
    for (; i < count; ++i) {
        float value = a[i];
        if (has_min && value < min_value)
            value = min_value;
        if (has_max && value > max_value)
            value = max_value;
        out[i] = value;
    }
}

SKI_AVX2_TARGET void clamp_f64(const double *a, double *out,
                                std::size_t count, bool has_min,
                                double min_value, bool has_max,
                                double max_value) {
    const __m256d low = _mm256_set1_pd(min_value);
    const __m256d high = _mm256_set1_pd(max_value);
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        __m256d values = _mm256_loadu_pd(a + i);
        if (has_min) {
            const __m256d mask =
                _mm256_cmp_pd(values, low, _CMP_LT_OQ);
            values = _mm256_blendv_pd(values, low, mask);
        }
        if (has_max) {
            const __m256d mask =
                _mm256_cmp_pd(values, high, _CMP_GT_OQ);
            values = _mm256_blendv_pd(values, high, mask);
        }
        _mm256_storeu_pd(out + i, values);
    }
    for (; i < count; ++i) {
        double value = a[i];
        if (has_min && value < min_value)
            value = min_value;
        if (has_max && value > max_value)
            value = max_value;
        out[i] = value;
    }
}

/* Transcendental kernels: polynomial approximations with the same range
 * reduction as libm.  Results are documented as within a small relative
 * error (see tensor_simd.h), not bit-identical to the scalar reference. */
SKI_AVX2_TARGET __m256 exp_f32x8(__m256 x) {
    const __m256 log2e = _mm256_set1_ps(1.44269504088896341f);
    const __m256 ln2_hi = _mm256_set1_ps(0.693145751953125f);
    const __m256 ln2_lo = _mm256_set1_ps(1.428606765330187e-6f);
    const __m256 kf = _mm256_round_ps(
        _mm256_mul_ps(x, log2e),
        _MM_FROUND_TO_NEAREST_INT | _MM_FROUND_NO_EXC);
    __m256 r = _mm256_sub_ps(x, _mm256_mul_ps(kf, ln2_hi));
    r = _mm256_sub_ps(r, _mm256_mul_ps(kf, ln2_lo));
    /* exp(r), |r| <= 0.3466: degree-6 Taylor (relative error < 2e-9). */
    __m256 p = _mm256_set1_ps(1.0f / 720.0f);
    p = _mm256_add_ps(_mm256_mul_ps(p, r), _mm256_set1_ps(1.0f / 120.0f));
    p = _mm256_add_ps(_mm256_mul_ps(p, r), _mm256_set1_ps(1.0f / 24.0f));
    p = _mm256_add_ps(_mm256_mul_ps(p, r), _mm256_set1_ps(1.0f / 6.0f));
    p = _mm256_add_ps(_mm256_mul_ps(p, r), _mm256_set1_ps(0.5f));
    p = _mm256_add_ps(_mm256_mul_ps(p, r), _mm256_set1_ps(1.0f));
    p = _mm256_add_ps(_mm256_mul_ps(p, r), _mm256_set1_ps(1.0f));
    const __m256i ki = _mm256_cvtps_epi32(kf);
    const __m256 scale = _mm256_castsi256_ps(_mm256_slli_epi32(
        _mm256_add_epi32(ki, _mm256_set1_epi32(127)), 23));
    __m256 result = _mm256_mul_ps(p, scale);
    result = _mm256_blendv_ps(
        result, _mm256_set1_ps(std::numeric_limits<float>::infinity()),
        _mm256_cmp_ps(x, _mm256_set1_ps(88.7228394f), _CMP_GT_OQ));
    result = _mm256_blendv_ps(
        result, _mm256_setzero_ps(),
        _mm256_cmp_ps(x, _mm256_set1_ps(-103.972084f), _CMP_LT_OQ));
    return result;
}

SKI_AVX2_TARGET __m256 log_f32x8(__m256 x) {
    const __m256 one = _mm256_set1_ps(1.0f);
    const __m256i bits = _mm256_castps_si256(x);
    __m256 e = _mm256_cvtepi32_ps(_mm256_sub_epi32(
        _mm256_srli_epi32(bits, 23), _mm256_set1_epi32(127)));
    __m256 m = _mm256_castsi256_ps(_mm256_or_si256(
        _mm256_and_si256(bits, _mm256_set1_epi32(0x007FFFFF)),
        _mm256_set1_epi32(127 << 23)));
    const __m256 too_big =
        _mm256_cmp_ps(m, _mm256_set1_ps(1.4142135f), _CMP_GT_OQ);
    m = _mm256_blendv_ps(m, _mm256_mul_ps(m, _mm256_set1_ps(0.5f)), too_big);
    e = _mm256_add_ps(e, _mm256_and_ps(too_big, one));
    const __m256 s = _mm256_div_ps(_mm256_sub_ps(m, one),
                                  _mm256_add_ps(m, one));
    const __m256 s2 = _mm256_mul_ps(s, s);
    /* log(m) = 2s (1 + s2/3 + s2^2/5 + ... + s2^4/9). */
    __m256 p = _mm256_set1_ps(1.0f / 9.0f);
    p = _mm256_add_ps(_mm256_mul_ps(p, s2), _mm256_set1_ps(1.0f / 7.0f));
    p = _mm256_add_ps(_mm256_mul_ps(p, s2), _mm256_set1_ps(1.0f / 5.0f));
    p = _mm256_add_ps(_mm256_mul_ps(p, s2), _mm256_set1_ps(1.0f / 3.0f));
    p = _mm256_add_ps(_mm256_mul_ps(p, s2), one);
    __m256 result = _mm256_add_ps(
        _mm256_mul_ps(e, _mm256_set1_ps(0.6931471805599453f)),
        _mm256_mul_ps(_mm256_mul_ps(s, p), _mm256_set1_ps(2.0f)));
    const __m256 zero = _mm256_setzero_ps();
    result = _mm256_blendv_ps(
        result, _mm256_set1_ps(-std::numeric_limits<float>::infinity()),
        _mm256_cmp_ps(x, zero, _CMP_EQ_OQ));
    result = _mm256_blendv_ps(
        result, _mm256_set1_ps(std::numeric_limits<float>::quiet_NaN()),
        _mm256_cmp_ps(x, zero, _CMP_LT_OQ));
    return result;
}

SKI_AVX2_TARGET __m256d exp_f64x4(__m256d x) {
    const __m256d log2e = _mm256_set1_pd(1.4426950408889634074);
    /* fdlibm split: k * ln2_hi is exact for small k. */
    const __m256d ln2_hi = _mm256_set1_pd(6.93147180369123816490e-01);
    const __m256d ln2_lo = _mm256_set1_pd(1.90821492927058770002e-10);
    const __m256d kf = _mm256_round_pd(
        _mm256_mul_pd(x, log2e),
        _MM_FROUND_TO_NEAREST_INT | _MM_FROUND_NO_EXC);
    __m256d r = _mm256_sub_pd(x, _mm256_mul_pd(kf, ln2_hi));
    r = _mm256_sub_pd(r, _mm256_mul_pd(kf, ln2_lo));
    /* exp(r), |r| <= 0.3466: degree-12 Taylor (relative error < 1e-15). */
    __m256d p = _mm256_set1_pd(1.0 / 479001600.0); /* 12! */
    p = _mm256_add_pd(_mm256_mul_pd(p, r), _mm256_set1_pd(1.0 / 39916800.0));
    p = _mm256_add_pd(_mm256_mul_pd(p, r), _mm256_set1_pd(1.0 / 3628800.0));
    p = _mm256_add_pd(_mm256_mul_pd(p, r), _mm256_set1_pd(1.0 / 362880.0));
    p = _mm256_add_pd(_mm256_mul_pd(p, r), _mm256_set1_pd(1.0 / 40320.0));
    p = _mm256_add_pd(_mm256_mul_pd(p, r), _mm256_set1_pd(1.0 / 5040.0));
    p = _mm256_add_pd(_mm256_mul_pd(p, r), _mm256_set1_pd(1.0 / 720.0));
    p = _mm256_add_pd(_mm256_mul_pd(p, r), _mm256_set1_pd(1.0 / 120.0));
    p = _mm256_add_pd(_mm256_mul_pd(p, r), _mm256_set1_pd(1.0 / 24.0));
    p = _mm256_add_pd(_mm256_mul_pd(p, r), _mm256_set1_pd(1.0 / 6.0));
    p = _mm256_add_pd(_mm256_mul_pd(p, r), _mm256_set1_pd(0.5));
    p = _mm256_add_pd(_mm256_mul_pd(p, r), _mm256_set1_pd(1.0));
    p = _mm256_add_pd(_mm256_mul_pd(p, r), _mm256_set1_pd(1.0));
    const __m128i ki = _mm256_cvtpd_epi32(kf);
    const __m128i shifted = _mm_slli_epi32(
        _mm_add_epi32(ki, _mm_set1_epi32(1023)), 20);
    const __m128i low = _mm_unpacklo_epi32(_mm_setzero_si128(), shifted);
    const __m128i high = _mm_unpackhi_epi32(_mm_setzero_si128(), shifted);
    const __m256d scale = _mm256_set_m128d(
        _mm_castsi128_pd(high), _mm_castsi128_pd(low));
    __m256d result = _mm256_mul_pd(p, scale);
    result = _mm256_blendv_pd(
        result, _mm256_set1_pd(std::numeric_limits<double>::infinity()),
        _mm256_cmp_pd(x, _mm256_set1_pd(709.782712893384), _CMP_GT_OQ));
    result = _mm256_blendv_pd(
        result, _mm256_setzero_pd(),
        _mm256_cmp_pd(x, _mm256_set1_pd(-745.1332191019411), _CMP_LT_OQ));
    return result;
}

SKI_AVX2_TARGET __m256d log_f64x4(__m256d x) {
    const __m256d one = _mm256_set1_pd(1.0);
    const __m256i bits = _mm256_castpd_si256(x);
    /* int64 exponent field -> double via the 2^52 magic number trick. */
    const __m256i magic_bits = _mm256_set1_epi64x(0x4330000000000000ll);
    const __m256d raw_exponent = _mm256_sub_pd(
        _mm256_castsi256_pd(_mm256_add_epi64(
            _mm256_srli_epi64(bits, 52), magic_bits)),
        _mm256_castsi256_pd(magic_bits));
    __m256d e = _mm256_sub_pd(raw_exponent, _mm256_set1_pd(1023.0));
    const __m256i mantissa = _mm256_set1_epi64x(0x000FFFFFFFFFFFFFll);
    __m256d m = _mm256_castsi256_pd(_mm256_or_si256(
        _mm256_and_si256(bits, mantissa), _mm256_set1_epi64x(1023ll << 52)));
    const __m256d too_big =
        _mm256_cmp_pd(m, _mm256_set1_pd(1.4142135623730951), _CMP_GT_OQ);
    m = _mm256_blendv_pd(m, _mm256_mul_pd(m, _mm256_set1_pd(0.5)), too_big);
    e = _mm256_add_pd(e, _mm256_and_pd(too_big, one));
    const __m256d s = _mm256_div_pd(_mm256_sub_pd(m, one),
                                   _mm256_add_pd(m, one));
    const __m256d s2 = _mm256_mul_pd(s, s);
    /* 2s (1 + s2/3 + ... + s2^8/17): |s| <= 0.1716. */
    __m256d p = _mm256_set1_pd(1.0 / 17.0);
    p = _mm256_add_pd(_mm256_mul_pd(p, s2), _mm256_set1_pd(1.0 / 15.0));
    p = _mm256_add_pd(_mm256_mul_pd(p, s2), _mm256_set1_pd(1.0 / 13.0));
    p = _mm256_add_pd(_mm256_mul_pd(p, s2), _mm256_set1_pd(1.0 / 11.0));
    p = _mm256_add_pd(_mm256_mul_pd(p, s2), _mm256_set1_pd(1.0 / 9.0));
    p = _mm256_add_pd(_mm256_mul_pd(p, s2), _mm256_set1_pd(1.0 / 7.0));
    p = _mm256_add_pd(_mm256_mul_pd(p, s2), _mm256_set1_pd(1.0 / 5.0));
    p = _mm256_add_pd(_mm256_mul_pd(p, s2), _mm256_set1_pd(1.0 / 3.0));
    p = _mm256_add_pd(_mm256_mul_pd(p, s2), one);
    __m256d result = _mm256_add_pd(
        _mm256_mul_pd(e, _mm256_set1_pd(0.6931471805599453)),
        _mm256_mul_pd(_mm256_mul_pd(s, p), _mm256_set1_pd(2.0)));
    const __m256d zero = _mm256_setzero_pd();
    result = _mm256_blendv_pd(
        result, _mm256_set1_pd(-std::numeric_limits<double>::infinity()),
        _mm256_cmp_pd(x, zero, _CMP_EQ_OQ));
    result = _mm256_blendv_pd(
        result, _mm256_set1_pd(std::numeric_limits<double>::quiet_NaN()),
        _mm256_cmp_pd(x, zero, _CMP_LT_OQ));
    return result;
}

SKI_AVX2_TARGET void exp_f32(const float *a, float *out, std::size_t count) {
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8)
        _mm256_storeu_ps(out + i, exp_f32x8(_mm256_loadu_ps(a + i)));
    for (; i < count; ++i)
        out[i] = std::exp(a[i]);
}

SKI_AVX2_TARGET void log_f32(const float *a, float *out, std::size_t count) {
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8)
        _mm256_storeu_ps(out + i, log_f32x8(_mm256_loadu_ps(a + i)));
    for (; i < count; ++i)
        out[i] = std::log(a[i]);
}

SKI_AVX2_TARGET void exp_f64(const double *a, double *out,
                               std::size_t count) {
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4)
        _mm256_storeu_pd(out + i, exp_f64x4(_mm256_loadu_pd(a + i)));
    for (; i < count; ++i)
        out[i] = std::exp(a[i]);
}

SKI_AVX2_TARGET void log_f64(const double *a, double *out,
                               std::size_t count) {
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4)
        _mm256_storeu_pd(out + i, log_f64x4(_mm256_loadu_pd(a + i)));
    for (; i < count; ++i)
        out[i] = std::log(a[i]);
}

/* T2 elementwise math kernels. */
SKI_AVX2_TARGET __m256 math_round_away_f32x8(__m256 x) {
    const __m256 sign_mask = _mm256_set1_ps(-0.0f);
    const __m256 abs_x = _mm256_andnot_ps(sign_mask, x);
    const __m256 truncated =
        _mm256_round_ps(x, _MM_FROUND_TO_ZERO | _MM_FROUND_NO_EXC);
    const __m256 fraction =
        _mm256_andnot_ps(sign_mask, _mm256_sub_ps(x, truncated));
    const __m256 bump =
        _mm256_cmp_ps(fraction, _mm256_set1_ps(0.5f), _CMP_GE_OQ);
    const __m256 sign_one = _mm256_or_ps(
        _mm256_and_ps(x, sign_mask), _mm256_set1_ps(1.0f));
    const __m256 rounded =
        _mm256_add_ps(truncated, _mm256_and_ps(bump, sign_one));
    const __m256 large =
        _mm256_cmp_ps(abs_x, _mm256_set1_ps(8388608.0f), _CMP_GE_OQ);
    __m256 result = _mm256_blendv_ps(rounded, x, large);
    const __m256 nan = _mm256_cmp_ps(x, x, _CMP_UNORD_Q);
    return _mm256_blendv_ps(result, x, nan);
}

SKI_AVX2_TARGET __m256d math_round_away_f64x4(__m256d x) {
    const __m256d sign_mask = _mm256_set1_pd(-0.0);
    const __m256d abs_x = _mm256_andnot_pd(sign_mask, x);
    const __m256d truncated =
        _mm256_round_pd(x, _MM_FROUND_TO_ZERO | _MM_FROUND_NO_EXC);
    const __m256d fraction =
        _mm256_andnot_pd(sign_mask, _mm256_sub_pd(x, truncated));
    const __m256d bump =
        _mm256_cmp_pd(fraction, _mm256_set1_pd(0.5), _CMP_GE_OQ);
    const __m256d sign_one = _mm256_or_pd(
        _mm256_and_pd(x, sign_mask), _mm256_set1_pd(1.0));
    const __m256d rounded =
        _mm256_add_pd(truncated, _mm256_and_pd(bump, sign_one));
    const __m256d large = _mm256_cmp_pd(
        abs_x, _mm256_set1_pd(4503599627370496.0), _CMP_GE_OQ);
    __m256d result = _mm256_blendv_pd(rounded, x, large);
    const __m256d nan = _mm256_cmp_pd(x, x, _CMP_UNORD_Q);
    return _mm256_blendv_pd(result, x, nan);
}

SKI_AVX2_TARGET __m256 math_sign_f32x8(__m256 x) {
    const __m256 zero = _mm256_setzero_ps();
    __m256 result = _mm256_setzero_ps();
    result = _mm256_blendv_ps(
        result, _mm256_set1_ps(1.0f),
        _mm256_cmp_ps(x, zero, _CMP_GT_OQ));
    result = _mm256_blendv_ps(
        result, _mm256_set1_ps(-1.0f),
        _mm256_cmp_ps(x, zero, _CMP_LT_OQ));
    const __m256 nan = _mm256_cmp_ps(x, x, _CMP_UNORD_Q);
    return _mm256_blendv_ps(result, x, nan);
}

SKI_AVX2_TARGET __m256d math_sign_f64x4(__m256d x) {
    const __m256d zero = _mm256_setzero_pd();
    __m256d result = _mm256_setzero_pd();
    result = _mm256_blendv_pd(
        result, _mm256_set1_pd(1.0),
        _mm256_cmp_pd(x, zero, _CMP_GT_OQ));
    result = _mm256_blendv_pd(
        result, _mm256_set1_pd(-1.0),
        _mm256_cmp_pd(x, zero, _CMP_LT_OQ));
    const __m256d nan = _mm256_cmp_pd(x, x, _CMP_UNORD_Q);
    return _mm256_blendv_pd(result, x, nan);
}

SKI_AVX2_TARGET __m256d math_log2_f64x4(__m256d x) {
    const __m256d one = _mm256_set1_pd(1.0);
    const __m256i bits = _mm256_castpd_si256(x);
    const __m256i magic_bits = _mm256_set1_epi64x(0x4330000000000000ll);
    const __m256d raw_exponent = _mm256_sub_pd(
        _mm256_castsi256_pd(_mm256_add_epi64(
            _mm256_srli_epi64(bits, 52), magic_bits)),
        _mm256_castsi256_pd(magic_bits));
    __m256d e = _mm256_sub_pd(raw_exponent, _mm256_set1_pd(1023.0));
    const __m256i mantissa = _mm256_set1_epi64x(0x000FFFFFFFFFFFFFll);
    __m256d m = _mm256_castsi256_pd(_mm256_or_si256(
        _mm256_and_si256(bits, mantissa),
        _mm256_set1_epi64x(1023ll << 52)));
    const __m256d too_big =
        _mm256_cmp_pd(m, _mm256_set1_pd(1.4142135623730951), _CMP_GT_OQ);
    m = _mm256_blendv_pd(m, _mm256_mul_pd(m, _mm256_set1_pd(0.5)), too_big);
    e = _mm256_add_pd(e, _mm256_and_pd(too_big, one));
    const __m256d s = _mm256_div_pd(_mm256_sub_pd(m, one),
                                    _mm256_add_pd(m, one));
    const __m256d s2 = _mm256_mul_pd(s, s);
    __m256d p = _mm256_set1_pd(1.0 / 17.0);
    p = _mm256_add_pd(_mm256_mul_pd(p, s2), _mm256_set1_pd(1.0 / 15.0));
    p = _mm256_add_pd(_mm256_mul_pd(p, s2), _mm256_set1_pd(1.0 / 13.0));
    p = _mm256_add_pd(_mm256_mul_pd(p, s2), _mm256_set1_pd(1.0 / 11.0));
    p = _mm256_add_pd(_mm256_mul_pd(p, s2), _mm256_set1_pd(1.0 / 9.0));
    p = _mm256_add_pd(_mm256_mul_pd(p, s2), _mm256_set1_pd(1.0 / 7.0));
    p = _mm256_add_pd(_mm256_mul_pd(p, s2), _mm256_set1_pd(1.0 / 5.0));
    p = _mm256_add_pd(_mm256_mul_pd(p, s2), _mm256_set1_pd(1.0 / 3.0));
    p = _mm256_add_pd(_mm256_mul_pd(p, s2), one);
    const __m256d log2e = _mm256_set1_pd(1.4426950408889634);
    const __m256d ln_m =
        _mm256_mul_pd(_mm256_mul_pd(s, p), _mm256_set1_pd(2.0));
    __m256d result = _mm256_add_pd(e, _mm256_mul_pd(ln_m, log2e));
    const __m256d zero = _mm256_setzero_pd();
    result = _mm256_blendv_pd(
        result, _mm256_set1_pd(-std::numeric_limits<double>::infinity()),
        _mm256_cmp_pd(x, zero, _CMP_EQ_OQ));
    result = _mm256_blendv_pd(
        result, _mm256_set1_pd(std::numeric_limits<double>::quiet_NaN()),
        _mm256_cmp_pd(x, zero, _CMP_LT_OQ));
    result = _mm256_blendv_pd(
        result, _mm256_set1_pd(std::numeric_limits<double>::infinity()),
        _mm256_cmp_pd(x, _mm256_set1_pd(
                             std::numeric_limits<double>::infinity()),
                      _CMP_EQ_OQ));
    result = _mm256_blendv_pd(
        result, x, _mm256_cmp_pd(x, x, _CMP_UNORD_Q));
    return result;
}

SKI_AVX2_TARGET __m256d math_log10_f64x4(__m256d x) {
    __m256d result = _mm256_mul_pd(
        log_f64x4(x), _mm256_set1_pd(0.43429448190325182765));
    result = _mm256_blendv_pd(
        result, _mm256_set1_pd(std::numeric_limits<double>::infinity()),
        _mm256_cmp_pd(x, _mm256_set1_pd(
                             std::numeric_limits<double>::infinity()),
                      _CMP_EQ_OQ));
    return _mm256_blendv_pd(result, x, _mm256_cmp_pd(x, x, _CMP_UNORD_Q));
}

SKI_AVX2_TARGET __m256d math_exp2_f64x4(__m256d x) {
    __m256d kf = _mm256_round_pd(
        x, _MM_FROUND_TO_NEAREST_INT | _MM_FROUND_NO_EXC);
    kf = _mm256_min_pd(kf, _mm256_set1_pd(1023.0));
    const __m256d f = _mm256_sub_pd(x, kf);
    const __m256d p = exp_f64x4(
        _mm256_mul_pd(f, _mm256_set1_pd(0.6931471805599453)));
    const __m128i ki = _mm256_cvtpd_epi32(kf);
    const __m128i shifted = _mm_slli_epi32(
        _mm_add_epi32(ki, _mm_set1_epi32(1023)), 20);
    const __m128i low = _mm_unpacklo_epi32(_mm_setzero_si128(), shifted);
    const __m128i high = _mm_unpackhi_epi32(_mm_setzero_si128(), shifted);
    const __m256d scale = _mm256_set_m128d(
        _mm_castsi128_pd(high), _mm_castsi128_pd(low));
    __m256d result = _mm256_mul_pd(p, scale);
    result = _mm256_blendv_pd(
        result, _mm256_set1_pd(std::numeric_limits<double>::infinity()),
        _mm256_cmp_pd(x, _mm256_set1_pd(1024.0), _CMP_GE_OQ));
    result = _mm256_blendv_pd(
        result, _mm256_setzero_pd(),
        _mm256_cmp_pd(x, _mm256_set1_pd(-1075.0), _CMP_LE_OQ));
    return _mm256_blendv_pd(result, x, _mm256_cmp_pd(x, x, _CMP_UNORD_Q));
}

SKI_AVX2_TARGET __m256 math_log2_f32x8(__m256 x) {
    const __m128 lo = _mm256_castps256_ps128(x);
    const __m128 hi = _mm256_extractf128_ps(x, 1);
    const __m256d dlo = _mm256_cvtps_pd(lo);
    const __m256d dhi = _mm256_cvtps_pd(hi);
    const __m256d rlo = math_log2_f64x4(dlo);
    const __m256d rhi = math_log2_f64x4(dhi);
    return _mm256_insertf128_ps(
        _mm256_castps128_ps256(_mm256_cvtpd_ps(rlo)),
        _mm256_cvtpd_ps(rhi), 1);
}

SKI_AVX2_TARGET __m256 math_log10_f32x8(__m256 x) {
    const __m128 lo = _mm256_castps256_ps128(x);
    const __m128 hi = _mm256_extractf128_ps(x, 1);
    const __m256d dlo = _mm256_cvtps_pd(lo);
    const __m256d dhi = _mm256_cvtps_pd(hi);
    const __m256d rlo = math_log10_f64x4(dlo);
    const __m256d rhi = math_log10_f64x4(dhi);
    return _mm256_insertf128_ps(
        _mm256_castps128_ps256(_mm256_cvtpd_ps(rlo)),
        _mm256_cvtpd_ps(rhi), 1);
}

SKI_AVX2_TARGET __m256 math_exp2_f32x8(__m256 x) {
    const __m128 lo = _mm256_castps256_ps128(x);
    const __m128 hi = _mm256_extractf128_ps(x, 1);
    const __m256d dlo = _mm256_cvtps_pd(lo);
    const __m256d dhi = _mm256_cvtps_pd(hi);
    const __m256d rlo = math_exp2_f64x4(dlo);
    const __m256d rhi = math_exp2_f64x4(dhi);
    return _mm256_insertf128_ps(
        _mm256_castps128_ps256(_mm256_cvtpd_ps(rlo)),
        _mm256_cvtpd_ps(rhi), 1);
}

SKI_AVX2_TARGET __m256 math_minimum_f32x8(__m256 a, __m256 b) {
    const __m256 mask = _mm256_cmp_ps(b, a, _CMP_LT_OQ);
    const __m256 result = _mm256_blendv_ps(a, b, mask);
    const __m256 nan = _mm256_or_ps(
        _mm256_cmp_ps(a, a, _CMP_UNORD_Q),
        _mm256_cmp_ps(b, b, _CMP_UNORD_Q));
    return _mm256_blendv_ps(
        result, _mm256_set1_ps(std::numeric_limits<float>::quiet_NaN()),
        nan);
}

SKI_AVX2_TARGET __m256 math_maximum_f32x8(__m256 a, __m256 b) {
    const __m256 mask = _mm256_cmp_ps(b, a, _CMP_GT_OQ);
    const __m256 result = _mm256_blendv_ps(a, b, mask);
    const __m256 nan = _mm256_or_ps(
        _mm256_cmp_ps(a, a, _CMP_UNORD_Q),
        _mm256_cmp_ps(b, b, _CMP_UNORD_Q));
    return _mm256_blendv_ps(
        result, _mm256_set1_ps(std::numeric_limits<float>::quiet_NaN()),
        nan);
}

SKI_AVX2_TARGET __m256d math_minimum_f64x4(__m256d a, __m256d b) {
    const __m256d mask = _mm256_cmp_pd(b, a, _CMP_LT_OQ);
    const __m256d result = _mm256_blendv_pd(a, b, mask);
    const __m256d nan = _mm256_or_pd(
        _mm256_cmp_pd(a, a, _CMP_UNORD_Q),
        _mm256_cmp_pd(b, b, _CMP_UNORD_Q));
    return _mm256_blendv_pd(
        result, _mm256_set1_pd(std::numeric_limits<double>::quiet_NaN()),
        nan);
}

SKI_AVX2_TARGET __m256d math_maximum_f64x4(__m256d a, __m256d b) {
    const __m256d mask = _mm256_cmp_pd(b, a, _CMP_GT_OQ);
    const __m256d result = _mm256_blendv_pd(a, b, mask);
    const __m256d nan = _mm256_or_pd(
        _mm256_cmp_pd(a, a, _CMP_UNORD_Q),
        _mm256_cmp_pd(b, b, _CMP_UNORD_Q));
    return _mm256_blendv_pd(
        result, _mm256_set1_pd(std::numeric_limits<double>::quiet_NaN()),
        nan);
}

SKI_AVX2_TARGET void math_unary_f32(const float *a, float *out,
                                    std::size_t count, int op) {
    const __m256 one = _mm256_set1_ps(1.0f);
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8) {
        const __m256 x = _mm256_loadu_ps(a + i);
        __m256 y = x;
        switch (static_cast<tensor_math_unary_op>(op)) {
            case TENSOR_MATH_FLOOR: y = _mm256_floor_ps(x); break;
            case TENSOR_MATH_CEIL: y = _mm256_ceil_ps(x); break;
            case TENSOR_MATH_ROUND: y = math_round_away_f32x8(x); break;
            case TENSOR_MATH_TRUNC:
                y = _mm256_round_ps(
                    x, _MM_FROUND_TO_ZERO | _MM_FROUND_NO_EXC);
                break;
            case TENSOR_MATH_SIGN: y = math_sign_f32x8(x); break;
            case TENSOR_MATH_RECIPROCAL: y = _mm256_div_ps(one, x); break;
            case TENSOR_MATH_RSQRT:
                y = _mm256_div_ps(one, _mm256_sqrt_ps(x));
                break;
            case TENSOR_MATH_EXP2: y = math_exp2_f32x8(x); break;
            case TENSOR_MATH_LOG2: y = math_log2_f32x8(x); break;
            case TENSOR_MATH_LOG10: y = math_log10_f32x8(x); break;
        }
        _mm256_storeu_ps(out + i, y);
    }
    math_unary_scalar(a + i, out + i, count - i, op);
}

SKI_AVX2_TARGET void math_unary_f64(const double *a, double *out,
                                    std::size_t count, int op) {
    const __m256d one = _mm256_set1_pd(1.0);
    const __m256d min_normal =
        _mm256_set1_pd(std::numeric_limits<double>::min());
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        const __m256d x = _mm256_loadu_pd(a + i);
        __m256d y = x;
        switch (static_cast<tensor_math_unary_op>(op)) {
            case TENSOR_MATH_FLOOR: y = _mm256_floor_pd(x); break;
            case TENSOR_MATH_CEIL: y = _mm256_ceil_pd(x); break;
            case TENSOR_MATH_ROUND: y = math_round_away_f64x4(x); break;
            case TENSOR_MATH_TRUNC:
                y = _mm256_round_pd(
                    x, _MM_FROUND_TO_ZERO | _MM_FROUND_NO_EXC);
                break;
            case TENSOR_MATH_SIGN: y = math_sign_f64x4(x); break;
            case TENSOR_MATH_RECIPROCAL: y = _mm256_div_pd(one, x); break;
            case TENSOR_MATH_RSQRT:
                y = _mm256_div_pd(one, _mm256_sqrt_pd(x));
                break;
            case TENSOR_MATH_EXP2: {
                y = math_exp2_f64x4(x);
                const __m256d small = _mm256_cmp_pd(
                    x, _mm256_set1_pd(-1022.5), _CMP_LT_OQ);
                const int small_mask = _mm256_movemask_pd(small);
                if (small_mask != 0) {
                    _mm256_storeu_pd(out + i, y);
                    double lanes[4];
                    _mm256_storeu_pd(lanes, x);
                    for (int lane = 0; lane < 4; ++lane)
                        if (small_mask & (1 << lane))
                            out[i + lane] = std::exp2(lanes[lane]);
                    continue;
                }
                break;
            }
            case TENSOR_MATH_LOG2:
            case TENSOR_MATH_LOG10: {
                y = op == TENSOR_MATH_LOG2 ? math_log2_f64x4(x)
                                           : math_log10_f64x4(x);
                const __m256d tiny = _mm256_and_pd(
                    _mm256_cmp_pd(x, _mm256_setzero_pd(), _CMP_GT_OQ),
                    _mm256_cmp_pd(x, min_normal, _CMP_LT_OQ));
                const int tiny_mask = _mm256_movemask_pd(tiny);
                if (tiny_mask != 0) {
                    _mm256_storeu_pd(out + i, y);
                    double lanes[4];
                    _mm256_storeu_pd(lanes, x);
                    for (int lane = 0; lane < 4; ++lane)
                        if (tiny_mask & (1 << lane))
                            out[i + lane] =
                                op == TENSOR_MATH_LOG2
                                    ? std::log2(lanes[lane])
                                    : std::log10(lanes[lane]);
                    continue;
                }
                break;
            }
        }
        _mm256_storeu_pd(out + i, y);
    }
    math_unary_scalar(a + i, out + i, count - i, op);
}

SKI_AVX2_TARGET void math_binary_f32(const float *a, const float *b,
                                     float *out, std::size_t count, int op) {
    if (op != TENSOR_MATH_MINIMUM && op != TENSOR_MATH_MAXIMUM) {
        math_binary_scalar(a, b, out, count, op);
        return;
    }
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8) {
        const __m256 left = _mm256_loadu_ps(a + i);
        const __m256 right = _mm256_loadu_ps(b + i);
        const __m256 result =
            op == TENSOR_MATH_MINIMUM ? math_minimum_f32x8(left, right)
                                      : math_maximum_f32x8(left, right);
        _mm256_storeu_ps(out + i, result);
    }
    math_binary_scalar(a + i, b + i, out + i, count - i, op);
}

SKI_AVX2_TARGET void math_binary_f64(const double *a, const double *b,
                                     double *out, std::size_t count,
                                     int op) {
    if (op != TENSOR_MATH_MINIMUM && op != TENSOR_MATH_MAXIMUM) {
        math_binary_scalar(a, b, out, count, op);
        return;
    }
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        const __m256d left = _mm256_loadu_pd(a + i);
        const __m256d right = _mm256_loadu_pd(b + i);
        const __m256d result =
            op == TENSOR_MATH_MINIMUM ? math_minimum_f64x4(left, right)
                                      : math_maximum_f64x4(left, right);
        _mm256_storeu_pd(out + i, result);
    }
    math_binary_scalar(a + i, b + i, out + i, count - i, op);
}

/* T1 comparison/logical/classification kernels. */
SKI_AVX2_TARGET void store_mask_f32x8(__m256 mask, unsigned char *out) {
    const __m256i bits = _mm256_and_si256(
        _mm256_castps_si256(mask), _mm256_set1_epi32(1));
    const __m128i p16 = _mm_packs_epi32(
        _mm256_castsi256_si128(bits), _mm256_extracti128_si256(bits, 1));
    const __m128i p8 = _mm_packus_epi16(p16, p16);
    _mm_storel_epi64(reinterpret_cast<__m128i *>(out), p8);
}

SKI_AVX2_TARGET void store_mask_f64x4(__m256d mask, unsigned char *out) {
    const __m256i bits = _mm256_and_si256(
        _mm256_castpd_si256(mask), _mm256_set1_epi64x(1));
    const __m256i gathered = _mm256_permutevar8x32_epi32(
        bits, _mm256_setr_epi32(0, 2, 4, 6, 0, 2, 4, 6));
    const __m128i low = _mm256_castsi256_si128(gathered);
    const __m128i p16 = _mm_packs_epi32(low, low);
    const __m128i p8 = _mm_packus_epi16(p16, p16);
    const std::uint32_t packed =
        static_cast<std::uint32_t>(_mm_cvtsi128_si32(p8));
    std::memcpy(out, &packed, sizeof(packed));
}

SKI_AVX2_TARGET __m256 compare_mask_f32x8(__m256 left, __m256 right,
                                          int op) {
    switch (static_cast<tensor_compare_op>(op)) {
        case TENSOR_CMP_EQ: return _mm256_cmp_ps(left, right, _CMP_EQ_OQ);
        case TENSOR_CMP_NE: return _mm256_cmp_ps(left, right, _CMP_NEQ_UQ);
        case TENSOR_CMP_LT: return _mm256_cmp_ps(left, right, _CMP_LT_OQ);
        case TENSOR_CMP_LE: return _mm256_cmp_ps(left, right, _CMP_LE_OQ);
        case TENSOR_CMP_GT: return _mm256_cmp_ps(left, right, _CMP_GT_OQ);
        case TENSOR_CMP_GE: return _mm256_cmp_ps(left, right, _CMP_GE_OQ);
    }
    return _mm256_setzero_ps();
}

SKI_AVX2_TARGET __m256d compare_mask_f64x4(__m256d left, __m256d right,
                                           int op) {
    switch (static_cast<tensor_compare_op>(op)) {
        case TENSOR_CMP_EQ: return _mm256_cmp_pd(left, right, _CMP_EQ_OQ);
        case TENSOR_CMP_NE: return _mm256_cmp_pd(left, right, _CMP_NEQ_UQ);
        case TENSOR_CMP_LT: return _mm256_cmp_pd(left, right, _CMP_LT_OQ);
        case TENSOR_CMP_LE: return _mm256_cmp_pd(left, right, _CMP_LE_OQ);
        case TENSOR_CMP_GT: return _mm256_cmp_pd(left, right, _CMP_GT_OQ);
        case TENSOR_CMP_GE: return _mm256_cmp_pd(left, right, _CMP_GE_OQ);
    }
    return _mm256_setzero_pd();
}

SKI_AVX2_TARGET void compare_f32(const float *a, const float *b,
                                 unsigned char *out, std::size_t count,
                                 int op) {
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8) {
        const __m256 left = _mm256_loadu_ps(a + i);
        const __m256 right = _mm256_loadu_ps(b + i);
        store_mask_f32x8(compare_mask_f32x8(left, right, op), out + i);
    }
    compare_scalar(a + i, b + i, out + i, count - i, op);
}

SKI_AVX2_TARGET void compare_f64(const double *a, const double *b,
                                 unsigned char *out, std::size_t count,
                                 int op) {
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        const __m256d left = _mm256_loadu_pd(a + i);
        const __m256d right = _mm256_loadu_pd(b + i);
        store_mask_f64x4(compare_mask_f64x4(left, right, op), out + i);
    }
    compare_scalar(a + i, b + i, out + i, count - i, op);
}

SKI_AVX2_TARGET void logical_binary_f32(const float *a, const float *b,
                                        unsigned char *out,
                                        std::size_t count, int op) {
    const __m256 zero = _mm256_setzero_ps();
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8) {
        const __m256 left = _mm256_loadu_ps(a + i);
        const __m256 right = _mm256_loadu_ps(b + i);
        const __m256 left_nz =
            _mm256_cmp_ps(left, zero, _CMP_NEQ_UQ);
        const __m256 right_nz =
            _mm256_cmp_ps(right, zero, _CMP_NEQ_UQ);
        const __m256 mask =
            op == TENSOR_LOGICAL_AND ? _mm256_and_ps(left_nz, right_nz)
                                     : _mm256_or_ps(left_nz, right_nz);
        store_mask_f32x8(mask, out + i);
    }
    logical_binary_scalar(a + i, b + i, out + i, count - i, op);
}

SKI_AVX2_TARGET void logical_binary_f64(const double *a, const double *b,
                                        unsigned char *out,
                                        std::size_t count, int op) {
    const __m256d zero = _mm256_setzero_pd();
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        const __m256d left = _mm256_loadu_pd(a + i);
        const __m256d right = _mm256_loadu_pd(b + i);
        const __m256d left_nz =
            _mm256_cmp_pd(left, zero, _CMP_NEQ_UQ);
        const __m256d right_nz =
            _mm256_cmp_pd(right, zero, _CMP_NEQ_UQ);
        const __m256d mask =
            op == TENSOR_LOGICAL_AND ? _mm256_and_pd(left_nz, right_nz)
                                     : _mm256_or_pd(left_nz, right_nz);
        store_mask_f64x4(mask, out + i);
    }
    logical_binary_scalar(a + i, b + i, out + i, count - i, op);
}

SKI_AVX2_TARGET void logical_binary_u8(const std::uint8_t *a,
                                       const std::uint8_t *b,
                                       unsigned char *out, std::size_t count,
                                       int op) {
    const __m256i zero = _mm256_setzero_si256();
    const __m256i ones = _mm256_set1_epi8(1);
    std::size_t i = 0;
    for (; i + 32 <= count; i += 32) {
        const __m256i left = _mm256_loadu_si256(
            reinterpret_cast<const __m256i *>(a + i));
        const __m256i right = _mm256_loadu_si256(
            reinterpret_cast<const __m256i *>(b + i));
        const __m256i left_nz = _mm256_xor_si256(
            _mm256_cmpeq_epi8(left, zero), _mm256_set1_epi8(-1));
        const __m256i right_nz = _mm256_xor_si256(
            _mm256_cmpeq_epi8(right, zero), _mm256_set1_epi8(-1));
        const __m256i mask =
            op == TENSOR_LOGICAL_AND ? _mm256_and_si256(left_nz, right_nz)
                                     : _mm256_or_si256(left_nz, right_nz);
        _mm256_storeu_si256(reinterpret_cast<__m256i *>(out + i),
                            _mm256_and_si256(mask, ones));
    }
    logical_binary_scalar(a + i, b + i, out + i, count - i, op);
}

SKI_AVX2_TARGET void logical_not_f32(const float *a, unsigned char *out,
                                     std::size_t count) {
    const __m256 zero = _mm256_setzero_ps();
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8) {
        const __m256 x = _mm256_loadu_ps(a + i);
        store_mask_f32x8(_mm256_cmp_ps(x, zero, _CMP_EQ_OQ), out + i);
    }
    logical_not_scalar(a + i, out + i, count - i);
}

SKI_AVX2_TARGET void logical_not_f64(const double *a, unsigned char *out,
                                     std::size_t count) {
    const __m256d zero = _mm256_setzero_pd();
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        const __m256d x = _mm256_loadu_pd(a + i);
        store_mask_f64x4(_mm256_cmp_pd(x, zero, _CMP_EQ_OQ), out + i);
    }
    logical_not_scalar(a + i, out + i, count - i);
}

SKI_AVX2_TARGET void logical_not_u8(const std::uint8_t *a,
                                    unsigned char *out, std::size_t count) {
    const __m256i zero = _mm256_setzero_si256();
    const __m256i ones = _mm256_set1_epi8(1);
    std::size_t i = 0;
    for (; i + 32 <= count; i += 32) {
        const __m256i x = _mm256_loadu_si256(
            reinterpret_cast<const __m256i *>(a + i));
        _mm256_storeu_si256(
            reinterpret_cast<__m256i *>(out + i),
            _mm256_and_si256(_mm256_cmpeq_epi8(x, zero), ones));
    }
    logical_not_scalar(a + i, out + i, count - i);
}

SKI_AVX2_TARGET void fp_check_f32(const float *a, unsigned char *out,
                                  std::size_t count, int op) {
    const __m256 sign_mask = _mm256_set1_ps(-0.0f);
    const __m256 inf = _mm256_set1_ps(
        std::numeric_limits<float>::infinity());
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8) {
        const __m256 x = _mm256_loadu_ps(a + i);
        __m256 mask = _mm256_setzero_ps();
        switch (static_cast<tensor_fp_check_op>(op)) {
            case TENSOR_FP_ISNAN:
                mask = _mm256_cmp_ps(x, x, _CMP_UNORD_Q);
                break;
            case TENSOR_FP_ISINF: {
                const __m256 abs_x = _mm256_andnot_ps(sign_mask, x);
                mask = _mm256_cmp_ps(abs_x, inf, _CMP_EQ_OQ);
                break;
            }
            case TENSOR_FP_ISFINITE: {
                const __m256 abs_x = _mm256_andnot_ps(sign_mask, x);
                mask = _mm256_cmp_ps(abs_x, inf, _CMP_LT_OQ);
                break;
            }
        }
        store_mask_f32x8(mask, out + i);
    }
    fp_check_scalar(a + i, out + i, count - i, op);
}

SKI_AVX2_TARGET void fp_check_f64(const double *a, unsigned char *out,
                                  std::size_t count, int op) {
    const __m256d sign_mask = _mm256_set1_pd(-0.0);
    const __m256d inf = _mm256_set1_pd(
        std::numeric_limits<double>::infinity());
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        const __m256d x = _mm256_loadu_pd(a + i);
        __m256d mask = _mm256_setzero_pd();
        switch (static_cast<tensor_fp_check_op>(op)) {
            case TENSOR_FP_ISNAN:
                mask = _mm256_cmp_pd(x, x, _CMP_UNORD_Q);
                break;
            case TENSOR_FP_ISINF: {
                const __m256d abs_x = _mm256_andnot_pd(sign_mask, x);
                mask = _mm256_cmp_pd(abs_x, inf, _CMP_EQ_OQ);
                break;
            }
            case TENSOR_FP_ISFINITE: {
                const __m256d abs_x = _mm256_andnot_pd(sign_mask, x);
                mask = _mm256_cmp_pd(abs_x, inf, _CMP_LT_OQ);
                break;
            }
        }
        store_mask_f64x4(mask, out + i);
    }
    fp_check_scalar(a + i, out + i, count - i, op);
}

/* T3 nonzero reductions: contiguous full reduction and per-lane axis counts. */
SKI_AVX2_TARGET std::uint64_t count_nonzero_f32(const float *a,
                                                std::size_t count) {
    const __m256 zero = _mm256_setzero_ps();
    const __m256i one = _mm256_set1_epi32(1);
    __m256i low = _mm256_setzero_si256();
    __m256i high = _mm256_setzero_si256();
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8) {
        const __m256 x = _mm256_loadu_ps(a + i);
        const __m256i bits = _mm256_and_si256(
            _mm256_castps_si256(_mm256_cmp_ps(x, zero, _CMP_NEQ_UQ)), one);
        low = _mm256_add_epi64(
            low, _mm256_cvtepu32_epi64(_mm256_castsi256_si128(bits)));
        high = _mm256_add_epi64(
            high, _mm256_cvtepu32_epi64(_mm256_extracti128_si256(bits, 1)));
    }
    alignas(32) std::uint64_t lanes[8];
    _mm256_storeu_si256(reinterpret_cast<__m256i *>(lanes), low);
    _mm256_storeu_si256(reinterpret_cast<__m256i *>(lanes + 4), high);
    std::uint64_t total = 0;
    for (std::uint64_t lane : lanes)
        total += lane;
    for (; i < count; ++i)
        if (a[i] != 0.0f)
            ++total;
    return total;
}

SKI_AVX2_TARGET std::uint64_t count_nonzero_f64(const double *a,
                                                std::size_t count) {
    const __m256d zero = _mm256_setzero_pd();
    const __m256i one = _mm256_set1_epi64x(1);
    __m256i accumulator = _mm256_setzero_si256();
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        const __m256d x = _mm256_loadu_pd(a + i);
        const __m256i bits = _mm256_and_si256(
            _mm256_castpd_si256(_mm256_cmp_pd(x, zero, _CMP_NEQ_UQ)), one);
        accumulator = _mm256_add_epi64(accumulator, bits);
    }
    alignas(32) std::uint64_t lanes[4];
    _mm256_storeu_si256(reinterpret_cast<__m256i *>(lanes), accumulator);
    std::uint64_t total = lanes[0] + lanes[1] + lanes[2] + lanes[3];
    for (; i < count; ++i)
        if (a[i] != 0.0)
            ++total;
    return total;
}

SKI_AVX2_TARGET std::uint64_t count_nonzero_u8(const std::uint8_t *a,
                                               std::size_t count) {
    const __m256i zero = _mm256_setzero_si256();
    const __m256i one = _mm256_set1_epi8(1);
    __m256i accumulator = _mm256_setzero_si256();
    std::size_t i = 0;
    for (; i + 32 <= count; i += 32) {
        const __m256i x = _mm256_loadu_si256(
            reinterpret_cast<const __m256i *>(a + i));
        const __m256i nonzero = _mm256_andnot_si256(
            _mm256_cmpeq_epi8(x, zero), one);
        accumulator = _mm256_add_epi64(
            accumulator, _mm256_sad_epu8(nonzero, zero));
    }
    alignas(32) std::uint64_t lanes[4];
    _mm256_storeu_si256(reinterpret_cast<__m256i *>(lanes), accumulator);
    std::uint64_t total = lanes[0] + lanes[1] + lanes[2] + lanes[3];
    for (; i < count; ++i)
        if (a[i] != 0)
            ++total;
    return total;
}

SKI_AVX2_TARGET void count_nonzero_axis_f32(const float *a,
                                            std::uint64_t *counts,
                                            std::size_t outer,
                                            std::size_t axis,
                                            std::size_t inner) {
    const __m256 zero = _mm256_setzero_ps();
    const __m256i one = _mm256_set1_epi32(1);
    for (std::size_t o = 0; o < outer; ++o) {
        const float *slice = a + o * axis * inner;
        std::uint64_t *out = counts + o * inner;
        std::size_t j = 0;
        for (; j + 8 <= inner; j += 8) {
            __m256i low = _mm256_setzero_si256();
            __m256i high = _mm256_setzero_si256();
            for (std::size_t k = 0; k < axis; ++k) {
                const __m256 x = _mm256_loadu_ps(slice + k * inner + j);
                const __m256i bits = _mm256_and_si256(
                    _mm256_castps_si256(
                        _mm256_cmp_ps(x, zero, _CMP_NEQ_UQ)),
                    one);
                low = _mm256_add_epi64(
                    low,
                    _mm256_cvtepu32_epi64(_mm256_castsi256_si128(bits)));
                high = _mm256_add_epi64(
                    high,
                    _mm256_cvtepu32_epi64(
                        _mm256_extracti128_si256(bits, 1)));
            }
            _mm256_storeu_si256(reinterpret_cast<__m256i *>(out + j), low);
            _mm256_storeu_si256(reinterpret_cast<__m256i *>(out + j + 4),
                                high);
        }
        for (; j < inner; ++j) {
            std::uint64_t total = 0;
            for (std::size_t k = 0; k < axis; ++k)
                if (slice[k * inner + j] != 0.0f)
                    ++total;
            out[j] = total;
        }
    }
}

SKI_AVX2_TARGET void count_nonzero_axis_f64(const double *a,
                                            std::uint64_t *counts,
                                            std::size_t outer,
                                            std::size_t axis,
                                            std::size_t inner) {
    const __m256d zero = _mm256_setzero_pd();
    const __m256i one = _mm256_set1_epi64x(1);
    for (std::size_t o = 0; o < outer; ++o) {
        const double *slice = a + o * axis * inner;
        std::uint64_t *out = counts + o * inner;
        std::size_t j = 0;
        for (; j + 4 <= inner; j += 4) {
            __m256i accumulator = _mm256_setzero_si256();
            for (std::size_t k = 0; k < axis; ++k) {
                const __m256d x =
                    _mm256_loadu_pd(slice + k * inner + j);
                const __m256i bits = _mm256_and_si256(
                    _mm256_castpd_si256(
                        _mm256_cmp_pd(x, zero, _CMP_NEQ_UQ)),
                    one);
                accumulator = _mm256_add_epi64(accumulator, bits);
            }
            _mm256_storeu_si256(reinterpret_cast<__m256i *>(out + j),
                                accumulator);
        }
        for (; j < inner; ++j) {
            std::uint64_t total = 0;
            for (std::size_t k = 0; k < axis; ++k)
                if (slice[k * inner + j] != 0.0)
                    ++total;
            out[j] = total;
        }
    }
}

SKI_AVX2_TARGET __m256 expm1_f32x8(__m256 y) {
    const __m256 log2e = _mm256_set1_ps(1.44269504088896341f);
    const __m256 ln2_hi = _mm256_set1_ps(0.693145751953125f);
    const __m256 ln2_lo = _mm256_set1_ps(1.428606765330187e-6f);
    const __m256 kf = _mm256_round_ps(
        _mm256_mul_ps(y, log2e),
        _MM_FROUND_TO_NEAREST_INT | _MM_FROUND_NO_EXC);
    __m256 r = _mm256_sub_ps(y, _mm256_mul_ps(kf, ln2_hi));
    r = _mm256_sub_ps(r, _mm256_mul_ps(kf, ln2_lo));
    /* exp(r) = 1 + r * q(r). */
    __m256 q = _mm256_set1_ps(1.0f / 720.0f);
    q = _mm256_add_ps(_mm256_mul_ps(q, r), _mm256_set1_ps(1.0f / 120.0f));
    q = _mm256_add_ps(_mm256_mul_ps(q, r), _mm256_set1_ps(1.0f / 24.0f));
    q = _mm256_add_ps(_mm256_mul_ps(q, r), _mm256_set1_ps(1.0f / 6.0f));
    q = _mm256_add_ps(_mm256_mul_ps(q, r), _mm256_set1_ps(0.5f));
    q = _mm256_add_ps(_mm256_mul_ps(q, r), _mm256_set1_ps(1.0f));
    const __m256i ki = _mm256_cvtps_epi32(kf);
    const __m256 scale = _mm256_castsi256_ps(_mm256_slli_epi32(
        _mm256_add_epi32(ki, _mm256_set1_epi32(127)), 23));
    const __m256 full = _mm256_mul_ps(
        _mm256_add_ps(_mm256_mul_ps(r, q), _mm256_set1_ps(1.0f)), scale);
    const __m256 zero_k =
        _mm256_cmp_ps(kf, _mm256_setzero_ps(), _CMP_EQ_OQ);
    return _mm256_blendv_ps(
        _mm256_sub_ps(full, _mm256_set1_ps(1.0f)),
        _mm256_mul_ps(r, q), zero_k);
}

SKI_AVX2_TARGET __m256d expm1_f64x4(__m256d y) {
    const __m256d log2e = _mm256_set1_pd(1.4426950408889634074);
    const __m256d ln2_hi = _mm256_set1_pd(6.93147180369123816490e-01);
    const __m256d ln2_lo = _mm256_set1_pd(1.90821492927058770002e-10);
    const __m256d kf = _mm256_round_pd(
        _mm256_mul_pd(y, log2e),
        _MM_FROUND_TO_NEAREST_INT | _MM_FROUND_NO_EXC);
    __m256d r = _mm256_sub_pd(y, _mm256_mul_pd(kf, ln2_hi));
    r = _mm256_sub_pd(r, _mm256_mul_pd(kf, ln2_lo));
    __m256d q = _mm256_set1_pd(1.0 / 479001600.0);
    q = _mm256_add_pd(_mm256_mul_pd(q, r), _mm256_set1_pd(1.0 / 39916800.0));
    q = _mm256_add_pd(_mm256_mul_pd(q, r), _mm256_set1_pd(1.0 / 3628800.0));
    q = _mm256_add_pd(_mm256_mul_pd(q, r), _mm256_set1_pd(1.0 / 362880.0));
    q = _mm256_add_pd(_mm256_mul_pd(q, r), _mm256_set1_pd(1.0 / 40320.0));
    q = _mm256_add_pd(_mm256_mul_pd(q, r), _mm256_set1_pd(1.0 / 5040.0));
    q = _mm256_add_pd(_mm256_mul_pd(q, r), _mm256_set1_pd(1.0 / 720.0));
    q = _mm256_add_pd(_mm256_mul_pd(q, r), _mm256_set1_pd(1.0 / 120.0));
    q = _mm256_add_pd(_mm256_mul_pd(q, r), _mm256_set1_pd(1.0 / 24.0));
    q = _mm256_add_pd(_mm256_mul_pd(q, r), _mm256_set1_pd(1.0 / 6.0));
    q = _mm256_add_pd(_mm256_mul_pd(q, r), _mm256_set1_pd(0.5));
    q = _mm256_add_pd(_mm256_mul_pd(q, r), _mm256_set1_pd(1.0));
    const __m128i ki = _mm256_cvtpd_epi32(kf);
    const __m128i shifted = _mm_slli_epi32(
        _mm_add_epi32(ki, _mm_set1_epi32(1023)), 20);
    const __m128i low = _mm_unpacklo_epi32(_mm_setzero_si128(), shifted);
    const __m128i high = _mm_unpackhi_epi32(_mm_setzero_si128(), shifted);
    const __m256d scale = _mm256_set_m128d(
        _mm_castsi128_pd(high), _mm_castsi128_pd(low));
    const __m256d full = _mm256_mul_pd(
        _mm256_add_pd(_mm256_mul_pd(r, q), _mm256_set1_pd(1.0)), scale);
    const __m256d zero_k =
        _mm256_cmp_pd(kf, _mm256_setzero_pd(), _CMP_EQ_OQ);
    return _mm256_blendv_pd(
        _mm256_sub_pd(full, _mm256_set1_pd(1.0)),
        _mm256_mul_pd(r, q), zero_k);
}

SKI_AVX2_TARGET __m256 tanh_f32x8(__m256 x) {
    const __m256 sign_mask = _mm256_set1_ps(-0.0f);
    const __m256 sign = _mm256_and_ps(x, sign_mask);
    __m256 ax = _mm256_andnot_ps(sign_mask, x);
    ax = _mm256_min_ps(ax, _mm256_set1_ps(9.0f));
    const __m256 em1 = expm1_f32x8(_mm256_mul_ps(ax, _mm256_set1_ps(2.0f)));
    const __m256 result = _mm256_div_ps(
        em1, _mm256_add_ps(em1, _mm256_set1_ps(2.0f)));
    return _mm256_or_ps(result, sign);
}

SKI_AVX2_TARGET __m256d tanh_f64x4(__m256d x) {
    const __m256d sign_mask = _mm256_set1_pd(-0.0);
    const __m256d sign = _mm256_and_pd(x, sign_mask);
    __m256d ax = _mm256_andnot_pd(sign_mask, x);
    ax = _mm256_min_pd(ax, _mm256_set1_pd(20.0));
    const __m256d em1 = expm1_f64x4(_mm256_mul_pd(ax, _mm256_set1_pd(2.0)));
    const __m256d result = _mm256_div_pd(
        em1, _mm256_add_pd(em1, _mm256_set1_pd(2.0)));
    return _mm256_or_pd(result, sign);
}

/* sin/cos share one pi/2 reduction; the quadrant picks sign and function. */
SKI_AVX2_TARGET void sincos_f32x8(__m256 x, __m256 *sin_out,
                                  __m256 *cos_out) {
    const __m256 two_over_pi = _mm256_set1_ps(0.6366197723675814f);
    const __m256 q = _mm256_round_ps(
        _mm256_mul_ps(x, two_over_pi),
        _MM_FROUND_TO_NEAREST_INT | _MM_FROUND_NO_EXC);
    const __m256 pio2_hi = _mm256_set1_ps(1.57079625129699707031f);
    const __m256 pio2_lo = _mm256_set1_ps(7.54978941586159635335e-8f);
    __m256 r = _mm256_sub_ps(x, _mm256_mul_ps(q, pio2_hi));
    r = _mm256_sub_ps(r, _mm256_mul_ps(q, pio2_lo));
    const __m256 r2 = _mm256_mul_ps(r, r);
    /* sin(r), |r| <= pi/4. */
    __m256 sp = _mm256_set1_ps(-1.0f / 39916800.0f);
    sp = _mm256_add_ps(_mm256_mul_ps(sp, r2), _mm256_set1_ps(1.0f / 362880.0f));
    sp = _mm256_add_ps(_mm256_mul_ps(sp, r2), _mm256_set1_ps(-1.0f / 5040.0f));
    sp = _mm256_add_ps(_mm256_mul_ps(sp, r2), _mm256_set1_ps(1.0f / 120.0f));
    sp = _mm256_add_ps(_mm256_mul_ps(sp, r2), _mm256_set1_ps(-1.0f / 6.0f));
    sp = _mm256_add_ps(_mm256_mul_ps(sp, r2), _mm256_set1_ps(1.0f));
    const __m256 sin_r = _mm256_mul_ps(r, sp);
    /* cos(r). */
    __m256 cp = _mm256_set1_ps(-1.0f / 3628800.0f);
    cp = _mm256_add_ps(_mm256_mul_ps(cp, r2), _mm256_set1_ps(1.0f / 40320.0f));
    cp = _mm256_add_ps(_mm256_mul_ps(cp, r2), _mm256_set1_ps(-1.0f / 720.0f));
    cp = _mm256_add_ps(_mm256_mul_ps(cp, r2), _mm256_set1_ps(1.0f / 24.0f));
    cp = _mm256_add_ps(_mm256_mul_ps(cp, r2), _mm256_set1_ps(-0.5f));
    cp = _mm256_add_ps(_mm256_mul_ps(cp, r2), _mm256_set1_ps(1.0f));
    const __m256 cos_r = cp;
    const __m256i quadrant = _mm256_and_si256(
        _mm256_cvtps_epi32(q), _mm256_set1_epi32(3));
    const __m256 is1 = _mm256_castsi256_ps(
        _mm256_cmpeq_epi32(quadrant, _mm256_set1_epi32(1)));
    const __m256 is2 = _mm256_castsi256_ps(
        _mm256_cmpeq_epi32(quadrant, _mm256_set1_epi32(2)));
    const __m256 is3 = _mm256_castsi256_ps(
        _mm256_cmpeq_epi32(quadrant, _mm256_set1_epi32(3)));
    const __m256 sign_mask = _mm256_set1_ps(-0.0f);
    __m256 sin_result = _mm256_blendv_ps(sin_r, cos_r, is1);
    sin_result = _mm256_blendv_ps(
        sin_result, _mm256_xor_ps(sin_r, sign_mask), is2);
    sin_result = _mm256_blendv_ps(
        sin_result, _mm256_xor_ps(cos_r, sign_mask), is3);
    __m256 cos_result = _mm256_blendv_ps(
        cos_r, _mm256_xor_ps(sin_r, sign_mask), is1);
    cos_result = _mm256_blendv_ps(
        cos_result, _mm256_xor_ps(cos_r, sign_mask), is2);
    cos_result = _mm256_blendv_ps(cos_result, sin_r, is3);
    *sin_out = sin_result;
    *cos_out = cos_result;
}

SKI_AVX2_TARGET void sincos_f64x4(__m256d x, __m256d *sin_out,
                                  __m256d *cos_out) {
    const __m256d two_over_pi = _mm256_set1_pd(0.63661977236758134308);
    const __m256d q = _mm256_round_pd(
        _mm256_mul_pd(x, two_over_pi),
        _MM_FROUND_TO_NEAREST_INT | _MM_FROUND_NO_EXC);
    const __m256d pio2_hi = _mm256_set1_pd(1.57079632673412561417);
    const __m256d pio2_lo = _mm256_set1_pd(6.07710050650619224932e-11);
    __m256d r = _mm256_sub_pd(x, _mm256_mul_pd(q, pio2_hi));
    r = _mm256_sub_pd(r, _mm256_mul_pd(q, pio2_lo));
    const __m256d r2 = _mm256_mul_pd(r, r);
    __m256d sp = _mm256_set1_pd(1.0 / 355687428096000.0);
    sp = _mm256_add_pd(_mm256_mul_pd(sp, r2),
                       _mm256_set1_pd(-1.0 / 1307674368000.0));
    sp = _mm256_add_pd(_mm256_mul_pd(sp, r2),
                       _mm256_set1_pd(1.0 / 6227020800.0));
    sp = _mm256_add_pd(_mm256_mul_pd(sp, r2),
                       _mm256_set1_pd(-1.0 / 39916800.0));
    sp = _mm256_add_pd(_mm256_mul_pd(sp, r2), _mm256_set1_pd(1.0 / 362880.0));
    sp = _mm256_add_pd(_mm256_mul_pd(sp, r2), _mm256_set1_pd(-1.0 / 5040.0));
    sp = _mm256_add_pd(_mm256_mul_pd(sp, r2), _mm256_set1_pd(1.0 / 120.0));
    sp = _mm256_add_pd(_mm256_mul_pd(sp, r2), _mm256_set1_pd(-1.0 / 6.0));
    sp = _mm256_add_pd(_mm256_mul_pd(sp, r2), _mm256_set1_pd(1.0));
    const __m256d sin_r = _mm256_mul_pd(r, sp);
    __m256d cp = _mm256_set1_pd(-1.0 / 6402373705728000.0);
    cp = _mm256_add_pd(_mm256_mul_pd(cp, r2),
                       _mm256_set1_pd(1.0 / 20922789888000.0));
    cp = _mm256_add_pd(_mm256_mul_pd(cp, r2),
                       _mm256_set1_pd(-1.0 / 87178291200.0));
    cp = _mm256_add_pd(_mm256_mul_pd(cp, r2),
                       _mm256_set1_pd(1.0 / 479001600.0));
    cp = _mm256_add_pd(_mm256_mul_pd(cp, r2),
                       _mm256_set1_pd(-1.0 / 3628800.0));
    cp = _mm256_add_pd(_mm256_mul_pd(cp, r2), _mm256_set1_pd(1.0 / 40320.0));
    cp = _mm256_add_pd(_mm256_mul_pd(cp, r2), _mm256_set1_pd(-1.0 / 720.0));
    cp = _mm256_add_pd(_mm256_mul_pd(cp, r2), _mm256_set1_pd(1.0 / 24.0));
    cp = _mm256_add_pd(_mm256_mul_pd(cp, r2), _mm256_set1_pd(-0.5));
    cp = _mm256_add_pd(_mm256_mul_pd(cp, r2), _mm256_set1_pd(1.0));
    const __m256d cos_r = cp;
    const __m128i q_int = _mm256_cvtpd_epi32(q);
    const __m128i quad32 = _mm_and_si128(q_int, _mm_set1_epi32(3));
    const __m256d quad = _mm256_cvtepi32_pd(quad32);
    const __m256d is1 = _mm256_cmp_pd(quad, _mm256_set1_pd(1.0), _CMP_EQ_OQ);
    const __m256d is2 = _mm256_cmp_pd(quad, _mm256_set1_pd(2.0), _CMP_EQ_OQ);
    const __m256d is3 = _mm256_cmp_pd(quad, _mm256_set1_pd(3.0), _CMP_EQ_OQ);
    const __m256d sign_mask = _mm256_set1_pd(-0.0);
    __m256d sin_result = _mm256_blendv_pd(sin_r, cos_r, is1);
    sin_result = _mm256_blendv_pd(
        sin_result, _mm256_xor_pd(sin_r, sign_mask), is2);
    sin_result = _mm256_blendv_pd(
        sin_result, _mm256_xor_pd(cos_r, sign_mask), is3);
    __m256d cos_result = _mm256_blendv_pd(
        cos_r, _mm256_xor_pd(sin_r, sign_mask), is1);
    cos_result = _mm256_blendv_pd(
        cos_result, _mm256_xor_pd(cos_r, sign_mask), is2);
    cos_result = _mm256_blendv_pd(cos_result, sin_r, is3);
    *sin_out = sin_result;
    *cos_out = cos_result;
}

SKI_AVX2_TARGET void tanh_f32(const float *a, float *out, std::size_t count) {
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8)
        _mm256_storeu_ps(out + i, tanh_f32x8(_mm256_loadu_ps(a + i)));
    for (; i < count; ++i)
        out[i] = std::tanh(a[i]);
}

SKI_AVX2_TARGET void tanh_f64(const double *a, double *out,
                              std::size_t count) {
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4)
        _mm256_storeu_pd(out + i, tanh_f64x4(_mm256_loadu_pd(a + i)));
    for (; i < count; ++i)
        out[i] = std::tanh(a[i]);
}

SKI_AVX2_TARGET void sin_f32(const float *a, float *out, std::size_t count) {
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8) {
        __m256 s;
        __m256 c;
        sincos_f32x8(_mm256_loadu_ps(a + i), &s, &c);
        _mm256_storeu_ps(out + i, s);
    }
    for (; i < count; ++i)
        out[i] = std::sin(a[i]);
}

SKI_AVX2_TARGET void cos_f32(const float *a, float *out, std::size_t count) {
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8) {
        __m256 s;
        __m256 c;
        sincos_f32x8(_mm256_loadu_ps(a + i), &s, &c);
        _mm256_storeu_ps(out + i, c);
    }
    for (; i < count; ++i)
        out[i] = std::cos(a[i]);
}

SKI_AVX2_TARGET void sin_f64(const double *a, double *out,
                              std::size_t count) {
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        __m256d s;
        __m256d c;
        sincos_f64x4(_mm256_loadu_pd(a + i), &s, &c);
        _mm256_storeu_pd(out + i, s);
    }
    for (; i < count; ++i)
        out[i] = std::sin(a[i]);
}

SKI_AVX2_TARGET void cos_f64(const double *a, double *out,
                              std::size_t count) {
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        __m256d s;
        __m256d c;
        sincos_f64x4(_mm256_loadu_pd(a + i), &s, &c);
        _mm256_storeu_pd(out + i, c);
    }
    for (; i < count; ++i)
        out[i] = std::cos(a[i]);
}

/* i16 matmul with exact i64 accumulation.  `_mm256_madd_epi16` produces
 * pairwise i32 sums; they are widened to i64 lanes so no intermediate
 * overflow can hide. */
SKI_AVX2_TARGET bool i16_lanes_fit(__m256i acc) {
    const __m256i minimum = _mm256_set1_epi64x(-32768);
    const __m256i maximum = _mm256_set1_epi64x(32767);
    const __m256i under = _mm256_cmpgt_epi64(minimum, acc);
    const __m256i over = _mm256_cmpgt_epi64(acc, maximum);
    const __m256i bad = _mm256_or_si256(under, over);
    return _mm256_testz_si256(bad, bad) != 0;
}

SKI_AVX2_TARGET void store_i16_lanes(std::int16_t *out, __m256i acc) {
    const __m256i gathered = _mm256_shuffle_epi32(acc, _MM_SHUFFLE(2, 0, 2, 0));
    const __m128i low = _mm256_castsi256_si128(gathered);
    const __m128i high = _mm256_extracti128_si256(gathered, 1);
    const __m128i four32 = _mm_unpacklo_epi64(low, high);
    const __m128i eight16 = _mm_packs_epi32(four32, four32);
    _mm_storel_epi64(reinterpret_cast<__m128i *>(out), eight16);
}

SKI_AVX2_TARGET bool i32_lanes_fit(__m256i acc) {
    const __m256i minimum = _mm256_set1_epi64x(std::numeric_limits<std::int32_t>::min());
    const __m256i maximum = _mm256_set1_epi64x(std::numeric_limits<std::int32_t>::max());
    const __m256i under = _mm256_cmpgt_epi64(minimum, acc);
    const __m256i over = _mm256_cmpgt_epi64(acc, maximum);
    const __m256i bad = _mm256_or_si256(under, over);
    return _mm256_testz_si256(bad, bad) != 0;
}

/* i32 matmul with exact i64 accumulation.  AVX2 can multiply only the even
 * 32-bit lanes into i64, so odd columns are handled by shifting `b` first. */
SKI_AVX2_TARGET bool matmul_i32(const std::int32_t *a, const std::int32_t *b,
                               std::int32_t *out, std::size_t m,
                               std::size_t k, std::size_t n) {
    for (std::size_t i = 0; i < m; ++i) {
        std::size_t j = 0;
        for (; j + 8 <= n; j += 8) {
            __m256i even = _mm256_setzero_si256();
            __m256i odd = _mm256_setzero_si256();
            __m256i overflow = _mm256_setzero_si256();
            for (std::size_t p = 0; p < k; ++p) {
                const __m256i av = _mm256_set1_epi32(a[i * k + p]);
                const __m256i bv = _mm256_loadu_si256(
                    reinterpret_cast<const __m256i *>(b + p * n + j));
                const __m256i even_product = _mm256_mul_epi32(av, bv);
                const __m256i even_sum = _mm256_add_epi64(even, even_product);
                overflow = _mm256_or_si256(
                    overflow,
                    _mm256_cmpgt_epi64(
                        _mm256_setzero_si256(),
                        _mm256_andnot_si256(
                            _mm256_xor_si256(even, even_product),
                            _mm256_xor_si256(even_sum, even))));
                even = even_sum;
                const __m256i odd_product = _mm256_mul_epi32(
                    av, _mm256_srli_epi64(bv, 32));
                const __m256i odd_sum = _mm256_add_epi64(odd, odd_product);
                overflow = _mm256_or_si256(
                    overflow,
                    _mm256_cmpgt_epi64(
                        _mm256_setzero_si256(),
                        _mm256_andnot_si256(
                            _mm256_xor_si256(odd, odd_product),
                            _mm256_xor_si256(odd_sum, odd))));
                odd = odd_sum;
            }
            if (!_mm256_testz_si256(overflow, overflow))
                return false;
            if (!i32_lanes_fit(even) || !i32_lanes_fit(odd))
                return false;
            std::int64_t even_lanes[4];
            std::int64_t odd_lanes[4];
            _mm256_storeu_si256(
                reinterpret_cast<__m256i *>(even_lanes), even);
            _mm256_storeu_si256(
                reinterpret_cast<__m256i *>(odd_lanes), odd);
            for (int t = 0; t < 4; ++t) {
                out[i * n + j + 2 * t] =
                    static_cast<std::int32_t>(even_lanes[t]);
                out[i * n + j + 2 * t + 1] =
                    static_cast<std::int32_t>(odd_lanes[t]);
            }
        }
        for (; j < n; ++j) {
            std::int64_t sum = 0;
            for (std::size_t p = 0; p < k; ++p) {
                std::int64_t product = 0;
                if (!checked_mul_i64_simd(a[i * k + p], b[p * n + j],
                                          &product) ||
                    !checked_add_i64_simd(sum, product, &sum))
                    return false;
            }
            if (sum < std::numeric_limits<std::int32_t>::min() ||
                sum > std::numeric_limits<std::int32_t>::max())
                return false;
            out[i * n + j] = static_cast<std::int32_t>(sum);
        }
    }
    return true;
}

SKI_AVX2_TARGET bool matmul_i16(const std::int16_t *a, const std::int16_t *b,
                               std::int16_t *out, std::size_t m,
                               std::size_t k, std::size_t n) {
    /* Products of i16 values fit i32 exactly; they are widened to i64
     * lanes for the accumulation so no intermediate can wrap. */
    for (std::size_t i = 0; i < m; ++i) {
        std::size_t j = 0;
        for (; j + 8 <= n; j += 8) {
            __m256i acc0 = _mm256_setzero_si256();
            __m256i acc1 = _mm256_setzero_si256();
            for (std::size_t p = 0; p < k; ++p) {
                const __m128i b16 = _mm_loadu_si128(
                    reinterpret_cast<const __m128i *>(b + p * n + j));
                const __m256i b32 = _mm256_cvtepi16_epi32(b16);
                const __m256i a32 =
                    _mm256_set1_epi32(a[i * k + p]);
                const __m256i product = _mm256_mullo_epi32(a32, b32);
                acc0 = _mm256_add_epi64(
                    acc0, _mm256_cvtepi32_epi64(
                              _mm256_castsi256_si128(product)));
                acc1 = _mm256_add_epi64(
                    acc1, _mm256_cvtepi32_epi64(
                              _mm256_extracti128_si256(product, 1)));
            }
            if (!i16_lanes_fit(acc0) || !i16_lanes_fit(acc1))
                return false;
            store_i16_lanes(out + i * n + j, acc0);
            store_i16_lanes(out + i * n + j + 4, acc1);
        }
        for (; j < n; ++j) {
            std::int64_t sum = 0;
            for (std::size_t p = 0; p < k; ++p) {
                std::int64_t product = 0;
                if (!checked_mul_i64_simd(a[i * k + p], b[p * n + j],
                                          &product) ||
                    !checked_add_i64_simd(sum, product, &sum))
                    return false;
            }
            if (sum < -32768 || sum > 32767)
                return false;
            out[i * n + j] = static_cast<std::int16_t>(sum);
        }
    }
    return true;
}

template <typename T>
SKI_AVX2_TARGET __m256i load_signed8(const T *a) {
    if constexpr (sizeof(T) == 1) {
        return _mm256_cvtepi8_epi32(
            _mm_loadl_epi64(reinterpret_cast<const __m128i *>(a)));
    } else if constexpr (sizeof(T) == 2) {
        return _mm256_cvtepi16_epi32(
            _mm_loadu_si128(reinterpret_cast<const __m128i *>(a)));
    } else {
        return _mm256_loadu_si256(reinterpret_cast<const __m256i *>(a));
    }
}

template <typename T>
SKI_AVX2_TARGET std::int64_t sum_signed_avx2(const T *a, std::size_t count) {
    __m256i acc = _mm256_setzero_si256();
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8) {
        const __m256i values = load_signed8(a + i);
        acc = _mm256_add_epi64(
            acc, _mm256_cvtepi32_epi64(_mm256_castsi256_si128(values)));
        acc = _mm256_add_epi64(
            acc, _mm256_cvtepi32_epi64(
                     _mm256_extracti128_si256(values, 1)));
    }
    std::int64_t lanes[4];
    _mm256_storeu_si256(reinterpret_cast<__m256i *>(lanes), acc);
    std::int64_t total = lanes[0] + lanes[1] + lanes[2] + lanes[3];
    for (; i < count; ++i)
        total += a[i];
    return total;
}

template <typename T>
SKI_AVX2_TARGET std::int64_t min_signed_avx2(const T *a, std::size_t count) {
    __m256i acc = _mm256_set1_epi32(std::numeric_limits<std::int32_t>::max());
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8)
        acc = _mm256_min_epi32(acc, load_signed8(a + i));
    std::int32_t lanes[8];
    _mm256_storeu_si256(reinterpret_cast<__m256i *>(lanes), acc);
    std::int32_t best = lanes[0];
    for (int lane = 1; lane < 8; ++lane)
        best = std::min(best, lanes[lane]);
    for (; i < count; ++i)
        best = std::min(best, static_cast<std::int32_t>(a[i]));
    return best;
}

template <typename T>
SKI_AVX2_TARGET std::int64_t max_signed_avx2(const T *a, std::size_t count) {
    __m256i acc = _mm256_set1_epi32(std::numeric_limits<std::int32_t>::min());
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8)
        acc = _mm256_max_epi32(acc, load_signed8(a + i));
    std::int32_t lanes[8];
    _mm256_storeu_si256(reinterpret_cast<__m256i *>(lanes), acc);
    std::int32_t best = lanes[0];
    for (int lane = 1; lane < 8; ++lane)
        best = std::max(best, lanes[lane]);
    for (; i < count; ++i)
        best = std::max(best, static_cast<std::int32_t>(a[i]));
    return best;
}

SKI_AVX2_TARGET void lerp_f32(float *dst, const float *other,
                                float self_factor, float other_factor,
                                std::size_t count) {
    const __m256 a = _mm256_set1_ps(self_factor);
    const __m256 b = _mm256_set1_ps(other_factor);
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8) {
        const __m256 left = _mm256_mul_ps(_mm256_loadu_ps(dst + i), a);
        const __m256 right = _mm256_mul_ps(_mm256_loadu_ps(other + i), b);
        _mm256_storeu_ps(dst + i, _mm256_add_ps(left, right));
    }
    for (; i < count; ++i)
        dst[i] = dst[i] * self_factor + other[i] * other_factor;
}

SKI_AVX2_TARGET void lerp_f64(double *dst, const double *other,
                                double self_factor, double other_factor,
                                std::size_t count) {
    const __m256d a = _mm256_set1_pd(self_factor);
    const __m256d b = _mm256_set1_pd(other_factor);
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        const __m256d left = _mm256_mul_pd(_mm256_loadu_pd(dst + i), a);
        const __m256d right = _mm256_mul_pd(_mm256_loadu_pd(other + i), b);
        _mm256_storeu_pd(dst + i, _mm256_add_pd(left, right));
    }
    for (; i < count; ++i)
        dst[i] = dst[i] * self_factor + other[i] * other_factor;
}

SKI_AVX2_FMA_TARGET void mul_add_f32_fma(const float *a, const float *b,
                                          const float *c, float *out,
                                          std::size_t count) {
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8)
        _mm256_storeu_ps(
            out + i,
            _mm256_fmadd_ps(_mm256_loadu_ps(a + i), _mm256_loadu_ps(b + i),
                            _mm256_loadu_ps(c + i)));
    for (; i < count; ++i)
        out[i] = a[i] * b[i] + c[i];
}

SKI_AVX2_FMA_TARGET void mul_add_f64_fma(const double *a, const double *b,
                                          const double *c, double *out,
                                          std::size_t count) {
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4)
        _mm256_storeu_pd(
            out + i,
            _mm256_fmadd_pd(_mm256_loadu_pd(a + i), _mm256_loadu_pd(b + i),
                            _mm256_loadu_pd(c + i)));
    for (; i < count; ++i)
        out[i] = a[i] * b[i] + c[i];
}

SKI_AVX2_FMA_TARGET void scale_add_f32_fma(const float *a, float factor,
                                           float addend, float *out,
                                           std::size_t count) {
    const __m256 f = _mm256_set1_ps(factor);
    const __m256 d = _mm256_set1_ps(addend);
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8)
        _mm256_storeu_ps(
            out + i, _mm256_fmadd_ps(_mm256_loadu_ps(a + i), f, d));
    for (; i < count; ++i)
        out[i] = a[i] * factor + addend;
}

SKI_AVX2_FMA_TARGET void scale_add_f64_fma(const double *a, double factor,
                                           double addend, double *out,
                                           std::size_t count) {
    const __m256d f = _mm256_set1_pd(factor);
    const __m256d d = _mm256_set1_pd(addend);
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4)
        _mm256_storeu_pd(
            out + i, _mm256_fmadd_pd(_mm256_loadu_pd(a + i), f, d));
    for (; i < count; ++i)
        out[i] = a[i] * factor + addend;
}

SKI_AVX2_TARGET double sum_squares_f32(const float *a, std::size_t count) {
    __m256d low = _mm256_setzero_pd();
    __m256d high = _mm256_setzero_pd();
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8) {
        const __m256 values = _mm256_loadu_ps(a + i);
        const __m256d low_d = _mm256_cvtps_pd(_mm256_castps256_ps128(values));
        const __m256d high_d = _mm256_cvtps_pd(
            _mm256_extractf128_ps(values, 1));
        low = _mm256_add_pd(low, _mm256_mul_pd(low_d, low_d));
        high = _mm256_add_pd(high, _mm256_mul_pd(high_d, high_d));
    }
    double lanes[4];
    _mm256_storeu_pd(lanes, _mm256_add_pd(low, high));
    double total = lanes[0] + lanes[1] + lanes[2] + lanes[3];
    for (; i < count; ++i) {
        const double value = (double)a[i];
        total += value * value;
    }
    return total;
}

SKI_AVX2_TARGET double sum_squares_f64(const double *a, std::size_t count) {
    __m256d accumulator = _mm256_setzero_pd();
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        const __m256d values = _mm256_loadu_pd(a + i);
        accumulator = _mm256_add_pd(accumulator,
                                   _mm256_mul_pd(values, values));
    }
    double lanes[4];
    _mm256_storeu_pd(lanes, accumulator);
    double total = lanes[0] + lanes[1] + lanes[2] + lanes[3];
    for (; i < count; ++i)
        total += a[i] * a[i];
    return total;
}

SKI_AVX2_TARGET float dot_f32(const float *a, const float *b,
                               std::size_t count) {
    __m256 accumulator = _mm256_setzero_ps();
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8)
        accumulator = _mm256_add_ps(
            accumulator,
            _mm256_mul_ps(_mm256_loadu_ps(a + i), _mm256_loadu_ps(b + i)));
    __m128 sum = _mm_add_ps(_mm256_castps256_ps128(accumulator),
                           _mm256_extractf128_ps(accumulator, 1));
    sum = _mm_hadd_ps(sum, sum);
    sum = _mm_hadd_ps(sum, sum);
    float total = _mm_cvtss_f32(sum);
    for (; i < count; ++i)
        total += a[i] * b[i];
    return total;
}

SKI_AVX2_TARGET double dot_f64(const double *a, const double *b,
                                 std::size_t count) {
    __m256d accumulator = _mm256_setzero_pd();
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4)
        accumulator = _mm256_add_pd(
            accumulator,
            _mm256_mul_pd(_mm256_loadu_pd(a + i), _mm256_loadu_pd(b + i)));
    double lanes[4];
    _mm256_storeu_pd(lanes, accumulator);
    double total = lanes[0] + lanes[1] + lanes[2] + lanes[3];
    for (; i < count; ++i)
        total += a[i] * b[i];
    return total;
}

SKI_AVX2_TARGET void axpy_f32(const float *a, float factor, float *out,
                               std::size_t count) {
    const __m256 f = _mm256_set1_ps(factor);
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8)
        _mm256_storeu_ps(out + i,
                         _mm256_add_ps(_mm256_loadu_ps(out + i),
                                       _mm256_mul_ps(f, _mm256_loadu_ps(a + i))));
    for (; i < count; ++i)
        out[i] += factor * a[i];
}

SKI_AVX2_TARGET void axpy_f64(const double *a, double factor, double *out,
                               std::size_t count) {
    const __m256d f = _mm256_set1_pd(factor);
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4)
        _mm256_storeu_pd(out + i,
                         _mm256_add_pd(_mm256_loadu_pd(out + i),
                                       _mm256_mul_pd(f, _mm256_loadu_pd(a + i))));
    for (; i < count; ++i)
        out[i] += factor * a[i];
}

SKI_AVX2_TARGET void attention_row_f32(
    const float *q_row, const float *k, const float *v,
    const double *mask_row, const double *bias_row, float *out_row,
    std::size_t sk, std::size_t dim, std::size_t v_dim, float scale,
    bool causal, std::int64_t causal_offset, std::size_t qi, float *scores,
    float *accumulator) {
    const float neg_inf = -std::numeric_limits<float>::infinity();
    for (std::size_t t = 0; t < sk; ++t) {
        const bool blocked =
            (causal && static_cast<std::int64_t>(t) >
                            causal_offset + static_cast<std::int64_t>(qi)) ||
            (mask_row && mask_row[t] <= 0.0);
        float score = blocked ? neg_inf
                              : dot_f32(q_row, k + t * dim, dim) * scale;
        if (!blocked && bias_row)
            score += static_cast<float>(bias_row[t]);
        scores[t] = score;
    }
    float running_max = neg_inf;
    float running_sum = 0.0f;
    std::fill(accumulator, accumulator + v_dim, 0.0f);
    constexpr std::size_t kBlock = 64;
    for (std::size_t start = 0; start < sk; start += kBlock) {
        const std::size_t stop = std::min(sk, start + kBlock);
        float block_max = neg_inf;
        for (std::size_t t = start; t < stop; ++t)
            block_max = std::max(block_max, scores[t]);
        const float new_max = std::max(running_max, block_max);
        const float alpha = std::exp(running_max - new_max);
        running_sum *= alpha;
        for (std::size_t d = 0; d < v_dim; ++d)
            accumulator[d] *= alpha;
        for (std::size_t t = start; t < stop; ++t) {
            const float weight = std::exp(scores[t] - new_max);
            running_sum += weight;
            axpy_f32(v + t * v_dim, weight, accumulator, v_dim);
        }
        running_max = new_max;
    }
    const float inverse = 1.0f / running_sum;
    for (std::size_t d = 0; d < v_dim; ++d)
        out_row[d] = accumulator[d] * inverse;
}

SKI_AVX2_TARGET void attention_row_f64(
    const double *q_row, const double *k, const double *v,
    const double *mask_row, const double *bias_row, double *out_row,
    std::size_t sk, std::size_t dim, std::size_t v_dim, double scale,
    bool causal, std::int64_t causal_offset, std::size_t qi, double *scores,
    double *accumulator) {
    const double neg_inf = -std::numeric_limits<double>::infinity();
    for (std::size_t t = 0; t < sk; ++t) {
        const bool blocked =
            (causal && static_cast<std::int64_t>(t) >
                            causal_offset + static_cast<std::int64_t>(qi)) ||
            (mask_row && mask_row[t] <= 0.0);
        double score = blocked ? neg_inf
                               : dot_f64(q_row, k + t * dim, dim) * scale;
        if (!blocked && bias_row)
            score += bias_row[t];
        scores[t] = score;
    }
    double running_max = neg_inf;
    double running_sum = 0.0;
    std::fill(accumulator, accumulator + v_dim, 0.0);
    constexpr std::size_t kBlock = 64;
    for (std::size_t start = 0; start < sk; start += kBlock) {
        const std::size_t stop = std::min(sk, start + kBlock);
        double block_max = neg_inf;
        for (std::size_t t = start; t < stop; ++t)
            block_max = std::max(block_max, scores[t]);
        const double new_max = std::max(running_max, block_max);
        const double alpha = std::exp(running_max - new_max);
        running_sum *= alpha;
        for (std::size_t d = 0; d < v_dim; ++d)
            accumulator[d] *= alpha;
        for (std::size_t t = start; t < stop; ++t) {
            const double weight = std::exp(scores[t] - new_max);
            running_sum += weight;
            axpy_f64(v + t * v_dim, weight, accumulator, v_dim);
        }
        running_max = new_max;
    }
    const double inverse = 1.0 / running_sum;
    for (std::size_t d = 0; d < v_dim; ++d)
        out_row[d] = accumulator[d] * inverse;
}

SKI_AVX2_TARGET void attention_backward_batch_f32(
    const float *q, const float *k, const float *v, const float *output,
    const float *grad_output, const double *mask, const double *bias,
    float *dq, float *dk, float *dv, std::size_t q_len, std::size_t k_len,
    std::size_t dim, std::size_t v_dim, float scale, bool causal,
    std::int64_t causal_offset, float *scores, float *deltas) {
    for (std::size_t t = 0; t < k_len; ++t) {
        for (std::size_t d = 0; d < dim; ++d)
            dk[t * dim + d] = 0.0f;
        for (std::size_t d = 0; d < v_dim; ++d)
            dv[t * v_dim + d] = 0.0f;
    }
    const float neg_inf = -std::numeric_limits<float>::infinity();
    for (std::size_t qi = 0; qi < q_len; ++qi) {
        const float *q_row = q + qi * dim;
        const float *do_row = grad_output + qi * v_dim;
        const float *o_row = output + qi * v_dim;
        float largest = neg_inf;
        for (std::size_t t = 0; t < k_len; ++t) {
            const bool blocked =
                (causal && static_cast<std::int64_t>(t) >
                                causal_offset + static_cast<std::int64_t>(qi)) ||
                (mask && mask[t] <= 0.0);
            float score = blocked ? neg_inf : dot_f32(q_row, k + t * dim, dim) * scale;
            if (!blocked && bias)
                score += static_cast<float>(bias[t]);
            scores[t] = score;
            largest = std::max(largest, score);
        }
        float total = 0.0f;
        for (std::size_t t = 0; t < k_len; ++t) {
            scores[t] = std::exp(scores[t] - largest);
            total += scores[t];
        }
        if (total > 0.0f) {
            for (std::size_t t = 0; t < k_len; ++t)
                scores[t] /= total;
        }
        const float dot_out = dot_f32(do_row, o_row, v_dim);
        for (std::size_t t = 0; t < k_len; ++t) {
            if (scores[t] == 0.0f) {
                deltas[t] = 0.0f;
                continue;
            }
            const float dp = dot_f32(do_row, v + t * v_dim, v_dim);
            deltas[t] = scores[t] * (dp - dot_out);
        }
        float *dq_row = dq + qi * dim;
        for (std::size_t d = 0; d < dim; ++d)
            dq_row[d] = 0.0f;
        for (std::size_t t = 0; t < k_len; ++t) {
            if (deltas[t] != 0.0f) {
                axpy_f32(k + t * dim, deltas[t] * scale, dq_row, dim);
                axpy_f32(q_row, deltas[t] * scale, dk + t * dim, dim);
            }
            if (scores[t] != 0.0f)
                axpy_f32(do_row, scores[t], dv + t * v_dim, v_dim);
        }
    }
}

SKI_AVX2_TARGET void attention_backward_batch_f64(
    const double *q, const double *k, const double *v, const double *output,
    const double *grad_output, const double *mask, const double *bias,
    double *dq, double *dk, double *dv, std::size_t q_len, std::size_t k_len,
    std::size_t dim, std::size_t v_dim, double scale, bool causal,
    std::int64_t causal_offset, double *scores, double *deltas) {
    for (std::size_t t = 0; t < k_len; ++t) {
        for (std::size_t d = 0; d < dim; ++d)
            dk[t * dim + d] = 0.0;
        for (std::size_t d = 0; d < v_dim; ++d)
            dv[t * v_dim + d] = 0.0;
    }
    const double neg_inf = -std::numeric_limits<double>::infinity();
    for (std::size_t qi = 0; qi < q_len; ++qi) {
        const double *q_row = q + qi * dim;
        const double *do_row = grad_output + qi * v_dim;
        const double *o_row = output + qi * v_dim;
        double largest = neg_inf;
        for (std::size_t t = 0; t < k_len; ++t) {
            const bool blocked =
                (causal && static_cast<std::int64_t>(t) >
                                causal_offset + static_cast<std::int64_t>(qi)) ||
                (mask && mask[t] <= 0.0);
            double score = blocked ? neg_inf : dot_f64(q_row, k + t * dim, dim) * scale;
            if (!blocked && bias)
                score += bias[t];
            scores[t] = score;
            largest = std::max(largest, score);
        }
        double total = 0.0;
        for (std::size_t t = 0; t < k_len; ++t) {
            scores[t] = std::exp(scores[t] - largest);
            total += scores[t];
        }
        if (total > 0.0) {
            for (std::size_t t = 0; t < k_len; ++t)
                scores[t] /= total;
        }
        const double dot_out = dot_f64(do_row, o_row, v_dim);
        for (std::size_t t = 0; t < k_len; ++t) {
            if (scores[t] == 0.0) {
                deltas[t] = 0.0;
                continue;
            }
            const double dp = dot_f64(do_row, v + t * v_dim, v_dim);
            deltas[t] = scores[t] * (dp - dot_out);
        }
        double *dq_row = dq + qi * dim;
        for (std::size_t d = 0; d < dim; ++d)
            dq_row[d] = 0.0;
        for (std::size_t t = 0; t < k_len; ++t) {
            if (deltas[t] != 0.0) {
                axpy_f64(k + t * dim, deltas[t] * scale, dq_row, dim);
                axpy_f64(q_row, deltas[t] * scale, dk + t * dim, dim);
            }
            if (scores[t] != 0.0)
                axpy_f64(do_row, scores[t], dv + t * v_dim, v_dim);
        }
    }
}

SKI_AVX2_TARGET double sum_f32(const float *a, std::size_t count) {
    __m256d low = _mm256_setzero_pd();
    __m256d high = _mm256_setzero_pd();
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8) {
        __m256 values = _mm256_loadu_ps(a + i);
        low = _mm256_add_pd(
            low, _mm256_cvtps_pd(_mm256_castps256_ps128(values)));
        high = _mm256_add_pd(
            high, _mm256_cvtps_pd(_mm256_extractf128_ps(values, 1)));
    }
    double lanes[4];
    _mm256_storeu_pd(lanes, _mm256_add_pd(low, high));
    double sum = lanes[0] + lanes[1] + lanes[2] + lanes[3];
    for (; i < count; ++i)
        sum += (double)a[i];
    return sum;
}

SKI_AVX2_TARGET double sum_f64(const double *a, std::size_t count) {
    __m256d accumulator = _mm256_setzero_pd();
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4)
        accumulator =
            _mm256_add_pd(accumulator, _mm256_loadu_pd(a + i));
    double lanes[4];
    _mm256_storeu_pd(lanes, accumulator);
    double sum = lanes[0] + lanes[1] + lanes[2] + lanes[3];
    for (; i < count; ++i)
        sum += a[i];
    return sum;
}

SKI_AVX2_TARGET double min_f32(const float *a, std::size_t count) {
    if (count == 0)
        return 0.0;
    __m256 accumulator = _mm256_set1_ps(a[0]);
    std::size_t i = 1;
    for (; i + 8 <= count; i += 8)
        accumulator =
            _mm256_min_ps(accumulator, _mm256_loadu_ps(a + i));
    float lanes[8];
    _mm256_storeu_ps(lanes, accumulator);
    double result = (double)a[0];
    for (float value : lanes)
        result = std::fmin(result, (double)value);
    for (; i < count; ++i)
        result = std::fmin(result, (double)a[i]);
    return result;
}

SKI_AVX2_TARGET double min_f64(const double *a, std::size_t count) {
    if (count == 0)
        return 0.0;
    __m256d accumulator = _mm256_set1_pd(a[0]);
    std::size_t i = 1;
    for (; i + 4 <= count; i += 4)
        accumulator =
            _mm256_min_pd(accumulator, _mm256_loadu_pd(a + i));
    double lanes[4];
    _mm256_storeu_pd(lanes, accumulator);
    double result = a[0];
    for (double value : lanes)
        result = std::fmin(result, value);
    for (; i < count; ++i)
        result = std::fmin(result, a[i]);
    return result;
}

SKI_AVX2_TARGET double max_f32(const float *a, std::size_t count) {
    if (count == 0)
        return 0.0;
    __m256 accumulator = _mm256_set1_ps(a[0]);
    std::size_t i = 1;
    for (; i + 8 <= count; i += 8)
        accumulator =
            _mm256_max_ps(accumulator, _mm256_loadu_ps(a + i));
    float lanes[8];
    _mm256_storeu_ps(lanes, accumulator);
    double result = (double)a[0];
    for (float value : lanes)
        result = std::fmax(result, (double)value);
    for (; i < count; ++i)
        result = std::fmax(result, (double)a[i]);
    return result;
}

SKI_AVX2_TARGET double max_f64(const double *a, std::size_t count) {
    if (count == 0)
        return 0.0;
    __m256d accumulator = _mm256_set1_pd(a[0]);
    std::size_t i = 1;
    for (; i + 4 <= count; i += 4)
        accumulator =
            _mm256_max_pd(accumulator, _mm256_loadu_pd(a + i));
    double lanes[4];
    _mm256_storeu_pd(lanes, accumulator);
    double result = a[0];
    for (double value : lanes)
        result = std::fmax(result, value);
    for (; i < count; ++i)
        result = std::fmax(result, a[i]);
    return result;
}

SKI_AVX2_TARGET void matmul_f32(const float *a, const float *b, float *out,
                                  std::size_t m, std::size_t k,
                                  std::size_t n) {
    std::vector<double> row(n, 0.0);
    for (std::size_t i = 0; i < m; ++i) {
        std::fill(row.begin(), row.end(), 0.0);
        for (std::size_t p = 0; p < k; ++p) {
            const __m256d factor = _mm256_set1_pd((double)a[i * k + p]);
            std::size_t j = 0;
            for (; j + 4 <= n; j += 4) {
                __m256d values = _mm256_cvtps_pd(
                    _mm_loadu_ps(b + p * n + j));
                __m256d accumulated = _mm256_loadu_pd(row.data() + j);
                accumulated = _mm256_add_pd(
                    accumulated, _mm256_mul_pd(factor, values));
                _mm256_storeu_pd(row.data() + j, accumulated);
            }
            for (; j < n; ++j)
                row[j] += (double)a[i * k + p] * (double)b[p * n + j];
        }
        for (std::size_t j = 0; j < n; ++j)
            out[i * n + j] = (float)row[j];
    }
}

SKI_AVX2_TARGET void matmul_f64(const double *a, const double *b,
                                  double *out, std::size_t m, std::size_t k,
                                  std::size_t n) {
    std::vector<double> row(n, 0.0);
    for (std::size_t i = 0; i < m; ++i) {
        std::fill(row.begin(), row.end(), 0.0);
        for (std::size_t p = 0; p < k; ++p) {
            const __m256d factor = _mm256_set1_pd(a[i * k + p]);
            std::size_t j = 0;
            for (; j + 4 <= n; j += 4) {
                __m256d accumulated = _mm256_loadu_pd(row.data() + j);
                accumulated = _mm256_add_pd(
                    accumulated,
                    _mm256_mul_pd(factor, _mm256_loadu_pd(b + p * n + j)));
                _mm256_storeu_pd(row.data() + j, accumulated);
            }
            for (; j < n; ++j)
                row[j] += a[i * k + p] * b[p * n + j];
        }
        std::copy(row.begin(), row.end(), out + i * n);
    }
}

/* Matmul with a fused output epilogue: bias add and optional relu are
 * applied while the accumulator row is still hot, instead of a second pass
 * over the output matrix. */
SKI_AVX2_TARGET void matmul_f32_epilogue(const float *a, const float *b,
                                          float *out, std::size_t m,
                                          std::size_t k, std::size_t n,
                                          const float *bias, int activation) {
    std::vector<double> row(n, 0.0);
    for (std::size_t i = 0; i < m; ++i) {
        std::fill(row.begin(), row.end(), 0.0);
        for (std::size_t p = 0; p < k; ++p) {
            const __m256d factor = _mm256_set1_pd((double)a[i * k + p]);
            std::size_t j = 0;
            for (; j + 4 <= n; j += 4) {
                const __m256d values = _mm256_cvtps_pd(
                    _mm_loadu_ps(b + p * n + j));
                __m256d accumulated = _mm256_loadu_pd(row.data() + j);
                accumulated = _mm256_add_pd(
                    accumulated, _mm256_mul_pd(factor, values));
                _mm256_storeu_pd(row.data() + j, accumulated);
            }
            for (; j < n; ++j)
                row[j] += (double)a[i * k + p] * (double)b[p * n + j];
        }
        for (std::size_t j = 0; j < n; ++j) {
            double value = row[j];
            if (bias)
                value += (double)bias[j];
            if (activation == 1 && value < 0.0)
                value = 0.0;
            out[i * n + j] = (float)value;
        }
    }
}

SKI_AVX2_TARGET void matmul_f64_epilogue(const double *a, const double *b,
                                          double *out, std::size_t m,
                                          std::size_t k, std::size_t n,
                                          const double *bias, int activation) {
    std::vector<double> row(n, 0.0);
    for (std::size_t i = 0; i < m; ++i) {
        std::fill(row.begin(), row.end(), 0.0);
        for (std::size_t p = 0; p < k; ++p) {
            const __m256d factor = _mm256_set1_pd(a[i * k + p]);
            std::size_t j = 0;
            for (; j + 4 <= n; j += 4) {
                __m256d accumulated = _mm256_loadu_pd(row.data() + j);
                accumulated = _mm256_add_pd(
                    accumulated,
                    _mm256_mul_pd(factor, _mm256_loadu_pd(b + p * n + j)));
                _mm256_storeu_pd(row.data() + j, accumulated);
            }
            for (; j < n; ++j)
                row[j] += a[i * k + p] * b[p * n + j];
        }
        for (std::size_t j = 0; j < n; ++j) {
            double value = row[j];
            if (bias)
                value += bias[j];
            if (activation == 1 && value < 0.0)
                value = 0.0;
            out[i * n + j] = value;
        }
    }
}

SKI_AVX2_TARGET void matmul_i8(const std::int8_t *a, const std::int8_t *b,
                                 std::int32_t *out, std::size_t m,
                                 std::size_t k, std::size_t n) {
    for (std::size_t i = 0; i < m; ++i) {
        std::size_t j = 0;
        for (; j + 32 <= n; j += 32) {
            __m256i acc0 = _mm256_setzero_si256();
            __m256i acc1 = _mm256_setzero_si256();
            __m256i acc2 = _mm256_setzero_si256();
            __m256i acc3 = _mm256_setzero_si256();
            for (std::size_t p = 0; p < k; ++p) {
                const __m256i a16 =
                    _mm256_set1_epi16(static_cast<short>(a[i * k + p]));
                const __m128i bytes0 = _mm_loadu_si128(
                    reinterpret_cast<const __m128i *>(b + p * n + j));
                const __m128i bytes1 = _mm_loadu_si128(
                    reinterpret_cast<const __m128i *>(b + p * n + j + 16));
                const __m256i product0 =
                    _mm256_mullo_epi16(a16, _mm256_cvtepi8_epi16(bytes0));
                const __m256i product1 =
                    _mm256_mullo_epi16(a16, _mm256_cvtepi8_epi16(bytes1));
                acc0 = _mm256_add_epi32(
                    acc0, _mm256_cvtepi16_epi32(
                              _mm256_castsi256_si128(product0)));
                acc1 = _mm256_add_epi32(
                    acc1, _mm256_cvtepi16_epi32(
                              _mm256_extracti128_si256(product0, 1)));
                acc2 = _mm256_add_epi32(
                    acc2, _mm256_cvtepi16_epi32(
                              _mm256_castsi256_si128(product1)));
                acc3 = _mm256_add_epi32(
                    acc3, _mm256_cvtepi16_epi32(
                              _mm256_extracti128_si256(product1, 1)));
            }
            _mm256_storeu_si256(
                reinterpret_cast<__m256i *>(out + i * n + j), acc0);
            _mm256_storeu_si256(
                reinterpret_cast<__m256i *>(out + i * n + j + 8), acc1);
            _mm256_storeu_si256(
                reinterpret_cast<__m256i *>(out + i * n + j + 16), acc2);
            _mm256_storeu_si256(
                reinterpret_cast<__m256i *>(out + i * n + j + 24), acc3);
        }
        for (; j + 16 <= n; j += 16) {
            __m256i acc0 = _mm256_setzero_si256();
            __m256i acc1 = _mm256_setzero_si256();
            for (std::size_t p = 0; p < k; ++p) {
                const __m128i bytes = _mm_loadu_si128(
                    reinterpret_cast<const __m128i *>(b + p * n + j));
                const __m256i b16 = _mm256_cvtepi8_epi16(bytes);
                const __m256i a16 =
                    _mm256_set1_epi16(static_cast<short>(a[i * k + p]));
                const __m256i product = _mm256_mullo_epi16(a16, b16);
                acc0 = _mm256_add_epi32(
                    acc0, _mm256_cvtepi16_epi32(
                              _mm256_castsi256_si128(product)));
                acc1 = _mm256_add_epi32(
                    acc1, _mm256_cvtepi16_epi32(
                              _mm256_extracti128_si256(product, 1)));
            }
            _mm256_storeu_si256(
                reinterpret_cast<__m256i *>(out + i * n + j), acc0);
            _mm256_storeu_si256(
                reinterpret_cast<__m256i *>(out + i * n + j + 8), acc1);
        }
        for (; j < n; ++j) {
            std::int32_t sum = 0;
            for (std::size_t p = 0; p < k; ++p)
                sum += static_cast<std::int32_t>(a[i * k + p]) *
                       static_cast<std::int32_t>(b[p * n + j]);
            out[i * n + j] = sum;
        }
    }
}

template <typename DstT, bool ColumnScale>
SKI_AVX2_TARGET void store_scaled_i32x8_avx2(
    __m256i acc, DstT *out, std::size_t index, const double *scales,
    const double *bias, double row_scale, double row_bias, bool has_bias) {
    __m256d scale_low;
    __m256d scale_high;
    __m256d bias_low;
    __m256d bias_high;
    if constexpr (ColumnScale) {
        scale_low = _mm256_loadu_pd(scales + index);
        scale_high = _mm256_loadu_pd(scales + index + 4);
        if (has_bias) {
            bias_low = _mm256_loadu_pd(bias + index);
            bias_high = _mm256_loadu_pd(bias + index + 4);
        }
    } else {
        scale_low = _mm256_set1_pd(row_scale);
        scale_high = scale_low;
        bias_low = _mm256_set1_pd(row_bias);
        bias_high = bias_low;
    }
    const __m128i low_i = _mm256_castsi256_si128(acc);
    const __m128i high_i = _mm256_extracti128_si256(acc, 1);
    __m256d low = _mm256_mul_pd(_mm256_cvtepi32_pd(low_i), scale_low);
    __m256d high = _mm256_mul_pd(_mm256_cvtepi32_pd(high_i), scale_high);
    if (has_bias) {
        low = _mm256_add_pd(low, bias_low);
        high = _mm256_add_pd(high, bias_high);
    }
    if constexpr (sizeof(DstT) == 4) {
        _mm_storeu_ps(out + index, _mm256_cvtpd_ps(low));
        _mm_storeu_ps(out + index + 4, _mm256_cvtpd_ps(high));
    } else {
        _mm256_storeu_pd(out + index, low);
        _mm256_storeu_pd(out + index + 4, high);
    }
}

template <typename DstT>
SKI_AVX2_TARGET void depthwise_conv_i8_scaled_avx2(
    const std::int8_t *x, const std::int8_t *weight, DstT *out,
    std::size_t batches, std::size_t channels, std::size_t height,
    std::size_t width, std::size_t kernel_h, std::size_t kernel_w,
    std::size_t padding, std::size_t dilation, std::size_t out_h,
    std::size_t out_w, const double *scales, const double *bias) {
    const bool has_bias = bias != nullptr;
    const long long out_w_limit = static_cast<long long>(out_w);
    auto clamp_index = [](long long value, long long limit) -> long long {
        if (value <= 0)
            return 0;
        if (value >= limit)
            return limit;
        return value;
    };
    long long safe_start = 0;
    long long safe_end = out_w_limit;
    for (std::size_t kw = 0; kw < kernel_w; ++kw) {
        const long long column_offset =
            static_cast<long long>(kw * dilation) -
            static_cast<long long>(padding);
        const long long start = clamp_index(-column_offset, out_w_limit);
        const long long end = clamp_index(
            static_cast<long long>(width) - column_offset, out_w_limit);
        if (start > safe_start)
            safe_start = start;
        if (end < safe_end)
            safe_end = end;
    }
    const std::size_t kernel_flat = kernel_h * kernel_w;
    for (std::size_t n = 0; n < batches; ++n) {
        for (std::size_t c = 0; c < channels; ++c) {
            const std::int8_t *plane =
                x + (n * channels + c) * height * width;
            const std::int8_t *weights = weight + c * kernel_flat;
            const double scale = scales[c];
            const double bias_value = has_bias ? bias[c] : 0.0;
            for (std::size_t oh = 0; oh < out_h; ++oh) {
                DstT *out_row =
                    out + ((n * channels + c) * out_h + oh) * out_w;
                std::size_t ow = 0;
                while (ow < static_cast<std::size_t>(safe_start)) {
                    depthwise_i8_scaled_pixel(
                        plane, weights, height, width, kernel_h, kernel_w,
                        padding, dilation, oh, ow, out_row + ow, scale,
                        bias_value, has_bias);
                    ++ow;
                }
                while (ow + 8 <= static_cast<std::size_t>(safe_end)) {
                    __m256i acc = _mm256_setzero_si256();
                    for (std::size_t kh = 0; kh < kernel_h; ++kh) {
                        const long long ih =
                            static_cast<long long>(oh) +
                            static_cast<long long>(kh * dilation) -
                            static_cast<long long>(padding);
                        if (ih < 0 ||
                            static_cast<std::size_t>(ih) >= height)
                            continue;
                        const std::int8_t *src_row =
                            plane + static_cast<std::size_t>(ih) * width;
                        for (std::size_t kw = 0; kw < kernel_w; ++kw) {
                            const long long column_offset =
                                static_cast<long long>(kw * dilation) -
                                static_cast<long long>(padding);
                            const std::size_t source_column =
                                static_cast<std::size_t>(
                                    static_cast<long long>(ow) +
                                    column_offset);
                            const __m128i bytes = _mm_loadl_epi64(
                                reinterpret_cast<const __m128i *>(
                                    src_row + source_column));
                            const __m256i values =
                                _mm256_cvtepi8_epi32(bytes);
                            const __m256i factor = _mm256_set1_epi32(
                                static_cast<int>(
                                    weights[kh * kernel_w + kw]));
                            acc = _mm256_add_epi32(
                                acc, _mm256_mullo_epi32(values, factor));
                        }
                    }
                    store_scaled_i32x8_avx2<DstT, false>(
                        acc, out_row, ow, nullptr, nullptr, scale,
                        bias_value, has_bias);
                    ow += 8;
                }
                while (ow < out_w) {
                    depthwise_i8_scaled_pixel(
                        plane, weights, height, width, kernel_h, kernel_w,
                        padding, dilation, oh, ow, out_row + ow, scale,
                        bias_value, has_bias);
                    ++ow;
                }
            }
        }
    }
}

template <typename DstT, bool ColumnScale>
SKI_AVX2_TARGET void matmul_i8_scaled_avx2(
    const std::int8_t *a, const std::int8_t *b, DstT *out, std::size_t m,
    std::size_t k, std::size_t n, const double *scales, const double *bias,
    bool has_bias) {
    for (std::size_t i = 0; i < m; ++i) {
        double row_scale = 0.0;
        double row_bias = 0.0;
        if constexpr (!ColumnScale) {
            row_scale = scales[i];
            if (has_bias)
                row_bias = bias[i];
        }
        std::size_t j = 0;
        for (; j + 32 <= n; j += 32) {
            __m256i acc0 = _mm256_setzero_si256();
            __m256i acc1 = _mm256_setzero_si256();
            __m256i acc2 = _mm256_setzero_si256();
            __m256i acc3 = _mm256_setzero_si256();
            for (std::size_t p = 0; p < k; ++p) {
                const __m256i a16 =
                    _mm256_set1_epi16(static_cast<short>(a[i * k + p]));
                const __m128i bytes0 = _mm_loadu_si128(
                    reinterpret_cast<const __m128i *>(b + p * n + j));
                const __m128i bytes1 = _mm_loadu_si128(
                    reinterpret_cast<const __m128i *>(b + p * n + j + 16));
                const __m256i product0 =
                    _mm256_mullo_epi16(a16, _mm256_cvtepi8_epi16(bytes0));
                const __m256i product1 =
                    _mm256_mullo_epi16(a16, _mm256_cvtepi8_epi16(bytes1));
                acc0 = _mm256_add_epi32(
                    acc0, _mm256_cvtepi16_epi32(
                              _mm256_castsi256_si128(product0)));
                acc1 = _mm256_add_epi32(
                    acc1, _mm256_cvtepi16_epi32(
                              _mm256_extracti128_si256(product0, 1)));
                acc2 = _mm256_add_epi32(
                    acc2, _mm256_cvtepi16_epi32(
                              _mm256_castsi256_si128(product1)));
                acc3 = _mm256_add_epi32(
                    acc3, _mm256_cvtepi16_epi32(
                              _mm256_extracti128_si256(product1, 1)));
            }
            DstT *row_out = out + i * n;
            store_scaled_i32x8_avx2<DstT, ColumnScale>(
                acc0, row_out, j, scales, bias, row_scale, row_bias, has_bias);
            store_scaled_i32x8_avx2<DstT, ColumnScale>(
                acc1, row_out, j + 8, scales, bias, row_scale, row_bias,
                has_bias);
            store_scaled_i32x8_avx2<DstT, ColumnScale>(
                acc2, row_out, j + 16, scales, bias, row_scale, row_bias,
                has_bias);
            store_scaled_i32x8_avx2<DstT, ColumnScale>(
                acc3, row_out, j + 24, scales, bias, row_scale, row_bias,
                has_bias);
        }
        for (; j + 16 <= n; j += 16) {
            __m256i acc0 = _mm256_setzero_si256();
            __m256i acc1 = _mm256_setzero_si256();
            for (std::size_t p = 0; p < k; ++p) {
                const __m128i bytes = _mm_loadu_si128(
                    reinterpret_cast<const __m128i *>(b + p * n + j));
                const __m256i b16 = _mm256_cvtepi8_epi16(bytes);
                const __m256i a16 =
                    _mm256_set1_epi16(static_cast<short>(a[i * k + p]));
                const __m256i product = _mm256_mullo_epi16(a16, b16);
                acc0 = _mm256_add_epi32(
                    acc0, _mm256_cvtepi16_epi32(
                              _mm256_castsi256_si128(product)));
                acc1 = _mm256_add_epi32(
                    acc1, _mm256_cvtepi16_epi32(
                              _mm256_extracti128_si256(product, 1)));
            }
            DstT *row_out = out + i * n;
            store_scaled_i32x8_avx2<DstT, ColumnScale>(
                acc0, row_out, j, scales, bias, row_scale, row_bias, has_bias);
            store_scaled_i32x8_avx2<DstT, ColumnScale>(
                acc1, row_out, j + 8, scales, bias, row_scale, row_bias,
                has_bias);
        }
        for (; j < n; ++j) {
            std::int32_t sum = 0;
            for (std::size_t p = 0; p < k; ++p)
                sum += static_cast<std::int32_t>(a[i * k + p]) *
                       static_cast<std::int32_t>(b[p * n + j]);
            double scale = row_scale;
            double offset = row_bias;
            if constexpr (ColumnScale) {
                scale = scales[j];
                if (has_bias)
                    offset = bias[j];
            }
            double value = static_cast<double>(sum) * scale;
            if (has_bias)
                value += offset;
            out[i * n + j] = static_cast<DstT>(value);
        }
    }
}

SKI_AVX2_F16C_FMA_TARGET void matmul_f16(const std::uint16_t *a,
                                       const std::uint16_t *b,
                                       std::uint16_t *out, std::size_t m,
                                       std::size_t k, std::size_t n) {
    std::vector<float> row(k, 0.0f);
    for (std::size_t i = 0; i < m; ++i) {
        for (std::size_t p = 0; p < k; ++p)
            row[p] = tensor_half_to_float(a[i * k + p]);
        std::size_t j = 0;
        for (; j + 16 <= n; j += 16) {
            __m256 acc0 = _mm256_setzero_ps();
            __m256 acc1 = _mm256_setzero_ps();
            for (std::size_t p = 0; p < k; ++p) {
                const __m256 factor = _mm256_set1_ps(row[p]);
                const __m128i bytes0 = _mm_loadu_si128(
                    reinterpret_cast<const __m128i *>(b + p * n + j));
                const __m128i bytes1 = _mm_loadu_si128(
                    reinterpret_cast<const __m128i *>(b + p * n + j + 8));
                acc0 = _mm256_fmadd_ps(factor, _mm256_cvtph_ps(bytes0), acc0);
                acc1 = _mm256_fmadd_ps(factor, _mm256_cvtph_ps(bytes1), acc1);
            }
            _mm_storeu_si128(
                reinterpret_cast<__m128i *>(out + i * n + j),
                _mm256_cvtps_ph(
                    acc0, _MM_FROUND_TO_NEAREST_INT | _MM_FROUND_NO_EXC));
            _mm_storeu_si128(
                reinterpret_cast<__m128i *>(out + i * n + j + 8),
                _mm256_cvtps_ph(
                    acc1, _MM_FROUND_TO_NEAREST_INT | _MM_FROUND_NO_EXC));
        }
        for (; j + 8 <= n; j += 8) {
            __m256 acc = _mm256_setzero_ps();
            for (std::size_t p = 0; p < k; ++p) {
                const __m128i bytes = _mm_loadu_si128(
                    reinterpret_cast<const __m128i *>(b + p * n + j));
                const __m256 values = _mm256_cvtph_ps(bytes);
                acc = _mm256_fmadd_ps(_mm256_set1_ps(row[p]), values, acc);
            }
            const __m128i packed = _mm256_cvtps_ph(
                acc, _MM_FROUND_TO_NEAREST_INT | _MM_FROUND_NO_EXC);
            _mm_storeu_si128(
                reinterpret_cast<__m128i *>(out + i * n + j), packed);
        }
        for (; j < n; ++j) {
            float sum = 0.0f;
            for (std::size_t p = 0; p < k; ++p)
                sum = std::fma(row[p], tensor_half_to_float(b[p * n + j]),
                               sum);
            out[i * n + j] = tensor_float_to_half(sum);
        }
    }
}

SKI_AVX2_TARGET __m256 load_bf16(const std::uint16_t *p) {
    const __m128i packed = _mm_loadu_si128(
        reinterpret_cast<const __m128i *>(p));
    __m256i wide = _mm256_cvtepu16_epi32(packed);
    wide = _mm256_slli_epi32(wide, 16);
    return _mm256_castsi256_ps(wide);
}

SKI_AVX2_TARGET void store_bf16(std::uint16_t *p, __m256 value) {
    __m256i bits = _mm256_castps_si256(value);
    const __m256i lsb = _mm256_and_si256(
        _mm256_srli_epi32(bits, 16), _mm256_set1_epi32(1));
    bits = _mm256_add_epi32(
        bits, _mm256_add_epi32(_mm256_set1_epi32(0x7FFF), lsb));
    bits = _mm256_srli_epi32(bits, 16);
    const __m128i low = _mm256_castsi256_si128(bits);
    const __m128i high = _mm256_extracti128_si256(bits, 1);
    _mm_storeu_si128(
        reinterpret_cast<__m128i *>(p), _mm_packus_epi32(low, high));
}

SKI_AVX2_FMA_TARGET void matmul_bf16(const std::uint16_t *a,
                                       const std::uint16_t *b,
                                       std::uint16_t *out, std::size_t m,
                                       std::size_t k, std::size_t n) {
    std::vector<float> row(k, 0.0f);
    for (std::size_t i = 0; i < m; ++i) {
        for (std::size_t p = 0; p < k; ++p)
            row[p] = tensor_bf16_to_float(a[i * k + p]);
        std::size_t j = 0;
        for (; j + 16 <= n; j += 16) {
            __m256 acc0 = _mm256_setzero_ps();
            __m256 acc1 = _mm256_setzero_ps();
            for (std::size_t p = 0; p < k; ++p) {
                const __m256 factor = _mm256_set1_ps(row[p]);
                acc0 = _mm256_fmadd_ps(
                    factor, load_bf16(b + p * n + j), acc0);
                acc1 = _mm256_fmadd_ps(
                    factor, load_bf16(b + p * n + j + 8), acc1);
            }
            store_bf16(out + i * n + j, acc0);
            store_bf16(out + i * n + j + 8, acc1);
        }
        for (; j + 8 <= n; j += 8) {
            __m256 acc = _mm256_setzero_ps();
            for (std::size_t p = 0; p < k; ++p)
                acc = _mm256_fmadd_ps(
                    _mm256_set1_ps(row[p]), load_bf16(b + p * n + j), acc);
            store_bf16(out + i * n + j, acc);
        }
        for (; j < n; ++j) {
            float sum = 0.0f;
            for (std::size_t p = 0; p < k; ++p)
                sum = std::fma(row[p], tensor_bf16_to_float(b[p * n + j]),
                               sum);
            out[i * n + j] = tensor_float_to_bf16(sum);
        }
    }
}

SKI_AVX2_TARGET inline __m256 apply_binary(__m256 left, __m256 right,
                                             int op) {
    switch (op) {
        case TENSOR_ADD: return _mm256_add_ps(left, right);
        case TENSOR_SUB: return _mm256_sub_ps(left, right);
        case TENSOR_MUL: return _mm256_mul_ps(left, right);
        case TENSOR_DIV: return _mm256_div_ps(left, right);
    }
    return left;
}

SKI_AVX2_F16C_TARGET void binary_f16(const std::uint16_t *a,
                                       const std::uint16_t *b,
                                       std::uint16_t *out,
                                       std::size_t count, int op) {
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8) {
        const __m256 left = _mm256_cvtph_ps(_mm_loadu_si128(
            reinterpret_cast<const __m128i *>(a + i)));
        const __m256 right = _mm256_cvtph_ps(_mm_loadu_si128(
            reinterpret_cast<const __m128i *>(b + i)));
        const __m256 result = apply_binary(left, right, op);
        _mm_storeu_si128(
            reinterpret_cast<__m128i *>(out + i),
            _mm256_cvtps_ph(result,
                            _MM_FROUND_TO_NEAREST_INT | _MM_FROUND_NO_EXC));
    }
    for (; i < count; ++i) {
        const float left = tensor_half_to_float(a[i]);
        const float right = tensor_half_to_float(b[i]);
        float result = left;
        switch (op) {
            case TENSOR_ADD: result = left + right; break;
            case TENSOR_SUB: result = left - right; break;
            case TENSOR_MUL: result = left * right; break;
            case TENSOR_DIV: result = left / right; break;
        }
        out[i] = tensor_float_to_half(result);
    }
}

SKI_AVX2_TARGET void binary_bf16(const std::uint16_t *a,
                                       const std::uint16_t *b,
                                       std::uint16_t *out,
                                       std::size_t count, int op) {
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8) {
        const __m256 left = load_bf16(a + i);
        const __m256 right = load_bf16(b + i);
        store_bf16(out + i, apply_binary(left, right, op));
    }
    for (; i < count; ++i) {
        const float left = tensor_bf16_to_float(a[i]);
        const float right = tensor_bf16_to_float(b[i]);
        float result = left;
        switch (op) {
            case TENSOR_ADD: result = left + right; break;
            case TENSOR_SUB: result = left - right; break;
            case TENSOR_MUL: result = left * right; break;
            case TENSOR_DIV: result = left / right; break;
        }
        out[i] = tensor_float_to_bf16(result);
    }
}

SKI_AVX2_F16C_TARGET void scale_f16(const std::uint16_t *a, float factor,
                                      std::uint16_t *out,
                                      std::size_t count) {
    const __m256 scale = _mm256_set1_ps(factor);
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8) {
        const __m256 values = _mm256_cvtph_ps(_mm_loadu_si128(
            reinterpret_cast<const __m128i *>(a + i)));
        _mm_storeu_si128(
            reinterpret_cast<__m128i *>(out + i),
            _mm256_cvtps_ph(_mm256_mul_ps(values, scale),
                            _MM_FROUND_TO_NEAREST_INT | _MM_FROUND_NO_EXC));
    }
    for (; i < count; ++i)
        out[i] = tensor_float_to_half(tensor_half_to_float(a[i]) * factor);
}

SKI_AVX2_TARGET void scale_bf16(const std::uint16_t *a, float factor,
                                      std::uint16_t *out,
                                      std::size_t count) {
    const __m256 scale = _mm256_set1_ps(factor);
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8)
        store_bf16(out + i, _mm256_mul_ps(load_bf16(a + i), scale));
    for (; i < count; ++i)
        out[i] = tensor_float_to_bf16(tensor_bf16_to_float(a[i]) * factor);
}

SKI_AVX2_TARGET double horizontal_sum_f32(__m256 values) {
    const __m256d low = _mm256_cvtps_pd(_mm256_castps256_ps128(values));
    const __m256d high = _mm256_cvtps_pd(_mm256_extractf128_ps(values, 1));
    double lanes[4];
    _mm256_storeu_pd(lanes, _mm256_add_pd(low, high));
    return lanes[0] + lanes[1] + lanes[2] + lanes[3];
}

SKI_AVX2_F16C_TARGET double sum_f16(const std::uint16_t *a,
                                      std::size_t count) {
    double sum = 0.0;
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8)
        sum += horizontal_sum_f32(_mm256_cvtph_ps(_mm_loadu_si128(
            reinterpret_cast<const __m128i *>(a + i))));
    for (; i < count; ++i)
        sum += static_cast<double>(tensor_half_to_float(a[i]));
    return sum;
}

SKI_AVX2_TARGET double sum_bf16(const std::uint16_t *a,
                                      std::size_t count) {
    double sum = 0.0;
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8)
        sum += horizontal_sum_f32(load_bf16(a + i));
    for (; i < count; ++i)
        sum += static_cast<double>(tensor_bf16_to_float(a[i]));
    return sum;
}

SKI_AVX2_F16C_TARGET double min_f16(const std::uint16_t *a,
                                      std::size_t count) {
    if (count == 0)
        return 0.0;
    __m256 acc = _mm256_set1_ps(tensor_half_to_float(a[0]));
    std::size_t i = 1;
    for (; i + 8 <= count; i += 8)
        acc = _mm256_min_ps(acc, _mm256_cvtph_ps(_mm_loadu_si128(
                                     reinterpret_cast<const __m128i *>(a + i))));
    float lanes[8];
    _mm256_storeu_ps(lanes, acc);
    double result = static_cast<double>(tensor_half_to_float(a[0]));
    for (float value : lanes)
        result = std::fmin(result, static_cast<double>(value));
    for (; i < count; ++i)
        result = std::fmin(
            result, static_cast<double>(tensor_half_to_float(a[i])));
    return result;
}

SKI_AVX2_F16C_TARGET double max_f16(const std::uint16_t *a,
                                      std::size_t count) {
    if (count == 0)
        return 0.0;
    __m256 acc = _mm256_set1_ps(tensor_half_to_float(a[0]));
    std::size_t i = 1;
    for (; i + 8 <= count; i += 8)
        acc = _mm256_max_ps(acc, _mm256_cvtph_ps(_mm_loadu_si128(
                                     reinterpret_cast<const __m128i *>(a + i))));
    float lanes[8];
    _mm256_storeu_ps(lanes, acc);
    double result = static_cast<double>(tensor_half_to_float(a[0]));
    for (float value : lanes)
        result = std::fmax(result, static_cast<double>(value));
    for (; i < count; ++i)
        result = std::fmax(
            result, static_cast<double>(tensor_half_to_float(a[i])));
    return result;
}

SKI_AVX2_TARGET double min_bf16(const std::uint16_t *a,
                                      std::size_t count) {
    if (count == 0)
        return 0.0;
    __m256 acc = _mm256_set1_ps(tensor_bf16_to_float(a[0]));
    std::size_t i = 1;
    for (; i + 8 <= count; i += 8)
        acc = _mm256_min_ps(acc, load_bf16(a + i));
    float lanes[8];
    _mm256_storeu_ps(lanes, acc);
    double result = static_cast<double>(tensor_bf16_to_float(a[0]));
    for (float value : lanes)
        result = std::fmin(result, static_cast<double>(value));
    for (; i < count; ++i)
        result = std::fmin(
            result, static_cast<double>(tensor_bf16_to_float(a[i])));
    return result;
}

SKI_AVX2_TARGET double max_bf16(const std::uint16_t *a,
                                      std::size_t count) {
    if (count == 0)
        return 0.0;
    __m256 acc = _mm256_set1_ps(tensor_bf16_to_float(a[0]));
    std::size_t i = 1;
    for (; i + 8 <= count; i += 8)
        acc = _mm256_max_ps(acc, load_bf16(a + i));
    float lanes[8];
    _mm256_storeu_ps(lanes, acc);
    double result = static_cast<double>(tensor_bf16_to_float(a[0]));
    for (float value : lanes)
        result = std::fmax(result, static_cast<double>(value));
    for (; i < count; ++i)
        result = std::fmax(
            result, static_cast<double>(tensor_bf16_to_float(a[i])));
    return result;
}

SKI_AVX2_TARGET std::uint64_t sum_u8(const std::uint8_t *a,
                                    std::size_t count) {
    __m256i accumulator = _mm256_setzero_si256();
    std::size_t i = 0;
    for (; i + 32 <= count; i += 32) {
        const __m256i values =
            _mm256_loadu_si256(reinterpret_cast<const __m256i *>(a + i));
        accumulator = _mm256_add_epi64(
            accumulator,
            _mm256_sad_epu8(values, _mm256_setzero_si256()));
    }
    alignas(32) std::uint64_t lanes[4];
    _mm256_storeu_si256(reinterpret_cast<__m256i *>(lanes), accumulator);
    std::uint64_t total = lanes[0] + lanes[1] + lanes[2] + lanes[3];
    for (; i < count; ++i)
        total += a[i];
    return total;
}

SKI_AVX2_TARGET std::uint64_t sum_u16(const std::uint16_t *a,
                                     std::size_t count) {
    const __m256i ones = _mm256_set1_epi16(1);
    const __m256i bias = _mm256_set1_epi16(static_cast<short>(0x8000));
    __m256i low = _mm256_setzero_si256();
    __m256i high = _mm256_setzero_si256();
    std::size_t i = 0;
    for (; i + 16 <= count; i += 16) {
        const __m256i values =
            _mm256_loadu_si256(reinterpret_cast<const __m256i *>(a + i));
        const __m256i signed_values = _mm256_xor_si256(values, bias);
        const __m256i pairs = _mm256_madd_epi16(signed_values, ones);
        low = _mm256_add_epi64(
            low, _mm256_cvtepi32_epi64(_mm256_castsi256_si128(pairs)));
        high = _mm256_add_epi64(
            high, _mm256_cvtepi32_epi64(_mm256_extracti128_si256(pairs, 1)));
    }
    alignas(32) std::int64_t lanes[8];
    _mm256_storeu_si256(reinterpret_cast<__m256i *>(lanes), low);
    _mm256_storeu_si256(reinterpret_cast<__m256i *>(lanes + 4), high);
    __int128 total = 0;
    for (std::int64_t lane : lanes)
        total += lane;
    total += static_cast<__int128>(32768) * static_cast<__int128>(i);
    for (; i < count; ++i)
        total += a[i];
    return static_cast<std::uint64_t>(total);
}

SKI_AVX2_TARGET std::uint64_t sum_u32(const std::uint32_t *a,
                                     std::size_t count) {
    __m256i low = _mm256_setzero_si256();
    __m256i high = _mm256_setzero_si256();
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8) {
        const __m256i values =
            _mm256_loadu_si256(reinterpret_cast<const __m256i *>(a + i));
        low = _mm256_add_epi64(
            low, _mm256_cvtepu32_epi64(_mm256_castsi256_si128(values)));
        high = _mm256_add_epi64(
            high, _mm256_cvtepu32_epi64(_mm256_extracti128_si256(values, 1)));
    }
    alignas(32) std::uint64_t lanes[8];
    _mm256_storeu_si256(reinterpret_cast<__m256i *>(lanes), low);
    _mm256_storeu_si256(reinterpret_cast<__m256i *>(lanes + 4), high);
    unsigned __int128 total = 0;
    for (std::uint64_t lane : lanes)
        total += lane;
    for (; i < count; ++i)
        total += a[i];
    return static_cast<std::uint64_t>(total);
}

SKI_AVX2_TARGET std::uint64_t min_u8(const std::uint8_t *a,
                                    std::size_t count) {
    if (count == 0)
        return 0;
    __m256i accumulator = _mm256_set1_epi8(static_cast<char>(0xFF));
    std::size_t i = 0;
    for (; i + 32 <= count; i += 32)
        accumulator = _mm256_min_epu8(
            accumulator,
            _mm256_loadu_si256(reinterpret_cast<const __m256i *>(a + i)));
    alignas(32) std::uint8_t lanes[32];
    _mm256_storeu_si256(reinterpret_cast<__m256i *>(lanes), accumulator);
    std::uint64_t result = 0xFF;
    for (std::uint8_t lane : lanes)
        result = std::min<std::uint64_t>(result, lane);
    for (; i < count; ++i)
        result = std::min<std::uint64_t>(result, a[i]);
    return result;
}

SKI_AVX2_TARGET std::uint64_t max_u8(const std::uint8_t *a,
                                    std::size_t count) {
    if (count == 0)
        return 0;
    __m256i accumulator = _mm256_setzero_si256();
    std::size_t i = 0;
    for (; i + 32 <= count; i += 32)
        accumulator = _mm256_max_epu8(
            accumulator,
            _mm256_loadu_si256(reinterpret_cast<const __m256i *>(a + i)));
    alignas(32) std::uint8_t lanes[32];
    _mm256_storeu_si256(reinterpret_cast<__m256i *>(lanes), accumulator);
    std::uint64_t result = 0;
    for (std::uint8_t lane : lanes)
        result = std::max<std::uint64_t>(result, lane);
    for (; i < count; ++i)
        result = std::max<std::uint64_t>(result, a[i]);
    return result;
}

SKI_AVX2_TARGET std::uint64_t min_u16(const std::uint16_t *a,
                                     std::size_t count) {
    if (count == 0)
        return 0;
    __m256i accumulator = _mm256_set1_epi16(static_cast<short>(0xFFFF));
    std::size_t i = 0;
    for (; i + 16 <= count; i += 16)
        accumulator = _mm256_min_epu16(
            accumulator,
            _mm256_loadu_si256(reinterpret_cast<const __m256i *>(a + i)));
    alignas(32) std::uint16_t lanes[16];
    _mm256_storeu_si256(reinterpret_cast<__m256i *>(lanes), accumulator);
    std::uint64_t result = 0xFFFF;
    for (std::uint16_t lane : lanes)
        result = std::min<std::uint64_t>(result, lane);
    for (; i < count; ++i)
        result = std::min<std::uint64_t>(result, a[i]);
    return result;
}

SKI_AVX2_TARGET std::uint64_t max_u16(const std::uint16_t *a,
                                     std::size_t count) {
    if (count == 0)
        return 0;
    __m256i accumulator = _mm256_setzero_si256();
    std::size_t i = 0;
    for (; i + 16 <= count; i += 16)
        accumulator = _mm256_max_epu16(
            accumulator,
            _mm256_loadu_si256(reinterpret_cast<const __m256i *>(a + i)));
    alignas(32) std::uint16_t lanes[16];
    _mm256_storeu_si256(reinterpret_cast<__m256i *>(lanes), accumulator);
    std::uint64_t result = 0;
    for (std::uint16_t lane : lanes)
        result = std::max<std::uint64_t>(result, lane);
    for (; i < count; ++i)
        result = std::max<std::uint64_t>(result, a[i]);
    return result;
}

SKI_AVX2_TARGET std::uint64_t min_u32(const std::uint32_t *a,
                                     std::size_t count) {
    if (count == 0)
        return 0;
    __m256i accumulator = _mm256_set1_epi32(-1);
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8)
        accumulator = _mm256_min_epu32(
            accumulator,
            _mm256_loadu_si256(reinterpret_cast<const __m256i *>(a + i)));
    alignas(32) std::uint32_t lanes[8];
    _mm256_storeu_si256(reinterpret_cast<__m256i *>(lanes), accumulator);
    std::uint64_t result = 0xFFFFFFFFu;
    for (std::uint32_t lane : lanes)
        result = std::min<std::uint64_t>(result, lane);
    for (; i < count; ++i)
        result = std::min<std::uint64_t>(result, a[i]);
    return result;
}

SKI_AVX2_TARGET std::uint64_t max_u32(const std::uint32_t *a,
                                     std::size_t count) {
    if (count == 0)
        return 0;
    __m256i accumulator = _mm256_setzero_si256();
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8)
        accumulator = _mm256_max_epu32(
            accumulator,
            _mm256_loadu_si256(reinterpret_cast<const __m256i *>(a + i)));
    alignas(32) std::uint32_t lanes[8];
    _mm256_storeu_si256(reinterpret_cast<__m256i *>(lanes), accumulator);
    std::uint64_t result = 0;
    for (std::uint32_t lane : lanes)
        result = std::max<std::uint64_t>(result, lane);
    for (; i < count; ++i)
        result = std::max<std::uint64_t>(result, a[i]);
    return result;
}

SKI_AVX2_TARGET void matmul_u8(const std::uint8_t *a, const std::uint8_t *b,
                              std::int32_t *out, std::size_t m,
                              std::size_t k, std::size_t n) {
    for (std::size_t i = 0; i < m; ++i) {
        std::size_t j = 0;
        for (; j + 32 <= n; j += 32) {
            __m256i acc0 = _mm256_setzero_si256();
            __m256i acc1 = _mm256_setzero_si256();
            __m256i acc2 = _mm256_setzero_si256();
            __m256i acc3 = _mm256_setzero_si256();
            for (std::size_t p = 0; p < k; ++p) {
                const __m256i a16 = _mm256_set1_epi16(
                    static_cast<short>(a[i * k + p]));
                const __m128i bytes0 = _mm_loadu_si128(
                    reinterpret_cast<const __m128i *>(b + p * n + j));
                const __m128i bytes1 = _mm_loadu_si128(
                    reinterpret_cast<const __m128i *>(b + p * n + j + 16));
                const __m256i product0 =
                    _mm256_mullo_epi16(a16, _mm256_cvtepu8_epi16(bytes0));
                const __m256i product1 =
                    _mm256_mullo_epi16(a16, _mm256_cvtepu8_epi16(bytes1));
                acc0 = _mm256_add_epi32(
                    acc0, _mm256_cvtepu16_epi32(
                              _mm256_castsi256_si128(product0)));
                acc1 = _mm256_add_epi32(
                    acc1, _mm256_cvtepu16_epi32(
                              _mm256_extracti128_si256(product0, 1)));
                acc2 = _mm256_add_epi32(
                    acc2, _mm256_cvtepu16_epi32(
                              _mm256_castsi256_si128(product1)));
                acc3 = _mm256_add_epi32(
                    acc3, _mm256_cvtepu16_epi32(
                              _mm256_extracti128_si256(product1, 1)));
            }
            _mm256_storeu_si256(
                reinterpret_cast<__m256i *>(out + i * n + j), acc0);
            _mm256_storeu_si256(
                reinterpret_cast<__m256i *>(out + i * n + j + 8), acc1);
            _mm256_storeu_si256(
                reinterpret_cast<__m256i *>(out + i * n + j + 16), acc2);
            _mm256_storeu_si256(
                reinterpret_cast<__m256i *>(out + i * n + j + 24), acc3);
        }
        for (; j + 16 <= n; j += 16) {
            __m256i acc0 = _mm256_setzero_si256();
            __m256i acc1 = _mm256_setzero_si256();
            for (std::size_t p = 0; p < k; ++p) {
                const __m128i bytes = _mm_loadu_si128(
                    reinterpret_cast<const __m128i *>(b + p * n + j));
                const __m256i b16 = _mm256_cvtepu8_epi16(bytes);
                const __m256i a16 = _mm256_set1_epi16(
                    static_cast<short>(a[i * k + p]));
                const __m256i product = _mm256_mullo_epi16(a16, b16);
                acc0 = _mm256_add_epi32(
                    acc0, _mm256_cvtepu16_epi32(
                              _mm256_castsi256_si128(product)));
                acc1 = _mm256_add_epi32(
                    acc1, _mm256_cvtepu16_epi32(
                              _mm256_extracti128_si256(product, 1)));
            }
            _mm256_storeu_si256(
                reinterpret_cast<__m256i *>(out + i * n + j), acc0);
            _mm256_storeu_si256(
                reinterpret_cast<__m256i *>(out + i * n + j + 8), acc1);
        }
        for (; j < n; ++j) {
            std::int32_t sum = 0;
            for (std::size_t p = 0; p < k; ++p)
                sum += static_cast<std::int32_t>(a[i * k + p]) *
                       static_cast<std::int32_t>(b[p * n + j]);
            out[i * n + j] = sum;
        }
    }
}

SKI_AVX2_TARGET inline __m256 simd_c64_conj_avx2(__m256 value) {
    const __m256 sign = _mm256_setr_ps(0.0f, -0.0f, 0.0f, -0.0f,
                                       0.0f, -0.0f, 0.0f, -0.0f);
    return _mm256_xor_ps(value, sign);
}

SKI_AVX2_TARGET inline __m256d simd_c128_conj_avx2(__m256d value) {
    const __m256d sign = _mm256_setr_pd(0.0, -0.0, 0.0, -0.0);
    return _mm256_xor_pd(value, sign);
}

SKI_AVX2_TARGET inline __m256 simd_c64_mul_avx2(__m256 left, __m256 right) {
    const __m256 left_re = _mm256_moveldup_ps(left);
    const __m256 left_im = _mm256_movehdup_ps(left);
    const __m256 right_swapped = _mm256_permute_ps(right, 0xB1);
    return _mm256_addsub_ps(_mm256_mul_ps(left_re, right),
                            _mm256_mul_ps(left_im, right_swapped));
}

SKI_AVX2_TARGET inline __m256d simd_c128_mul_avx2(__m256d left,
                                                  __m256d right) {
    const __m256d left_re = _mm256_unpacklo_pd(left, left);
    const __m256d left_im = _mm256_unpackhi_pd(left, left);
    const __m256d right_swapped = _mm256_permute_pd(right, 0x5);
    return _mm256_addsub_pd(_mm256_mul_pd(left_re, right),
                            _mm256_mul_pd(left_im, right_swapped));
}

SKI_AVX2_TARGET void add_c64_avx2(const float *a, const float *b, float *out,
                                  std::size_t count) {
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        const __m256 left = _mm256_loadu_ps(a + 2 * i);
        const __m256 right = _mm256_loadu_ps(b + 2 * i);
        _mm256_storeu_ps(out + 2 * i, _mm256_add_ps(left, right));
    }
    for (; i < count; ++i) {
        out[2 * i] = a[2 * i] + b[2 * i];
        out[2 * i + 1] = a[2 * i + 1] + b[2 * i + 1];
    }
}

SKI_AVX2_TARGET void sub_c64_avx2(const float *a, const float *b, float *out,
                                  std::size_t count) {
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        const __m256 left = _mm256_loadu_ps(a + 2 * i);
        const __m256 right = _mm256_loadu_ps(b + 2 * i);
        _mm256_storeu_ps(out + 2 * i, _mm256_sub_ps(left, right));
    }
    for (; i < count; ++i) {
        out[2 * i] = a[2 * i] - b[2 * i];
        out[2 * i + 1] = a[2 * i + 1] - b[2 * i + 1];
    }
}

SKI_AVX2_TARGET void mul_c64_avx2(const float *a, const float *b, float *out,
                                  std::size_t count) {
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        const __m256 left = _mm256_loadu_ps(a + 2 * i);
        const __m256 right = _mm256_loadu_ps(b + 2 * i);
        _mm256_storeu_ps(out + 2 * i, simd_c64_mul_avx2(left, right));
    }
    for (; i < count; ++i) {
        const double ar = static_cast<double>(a[2 * i]);
        const double ai = static_cast<double>(a[2 * i + 1]);
        const double br = static_cast<double>(b[2 * i]);
        const double bi = static_cast<double>(b[2 * i + 1]);
        out[2 * i] = static_cast<float>(ar * br - ai * bi);
        out[2 * i + 1] = static_cast<float>(ar * bi + ai * br);
    }
}

SKI_AVX2_TARGET void div_c64_avx2(const float *a, const float *b, float *out,
                                  std::size_t count) {
    const __m256 zero = _mm256_setzero_ps();
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        const __m256 left = _mm256_loadu_ps(a + 2 * i);
        const __m256 right = _mm256_loadu_ps(b + 2 * i);
        const __m256 numerator =
            simd_c64_mul_avx2(left, simd_c64_conj_avx2(right));
        const __m256 right_re = _mm256_moveldup_ps(right);
        const __m256 right_im = _mm256_movehdup_ps(right);
        const __m256 denominator =
            _mm256_add_ps(_mm256_mul_ps(right_re, right_re),
                          _mm256_mul_ps(right_im, right_im));
        const __m256 quotient = _mm256_div_ps(numerator, denominator);
        const __m256 nonzero =
            _mm256_cmp_ps(denominator, zero, _CMP_NEQ_UQ);
        _mm256_storeu_ps(out + 2 * i, _mm256_and_ps(quotient, nonzero));
    }
    for (; i < count; ++i) {
        const double ar = static_cast<double>(a[2 * i]);
        const double ai = static_cast<double>(a[2 * i + 1]);
        const double br = static_cast<double>(b[2 * i]);
        const double bi = static_cast<double>(b[2 * i + 1]);
        const double denominator = br * br + bi * bi;
        double real_value = 0.0;
        double imag_value = 0.0;
        if (denominator != 0.0) {
            real_value = (ar * br + ai * bi) / denominator;
            imag_value = (ai * br - ar * bi) / denominator;
        }
        out[2 * i] = static_cast<float>(real_value);
        out[2 * i + 1] = static_cast<float>(imag_value);
    }
}

SKI_AVX2_TARGET void add_c128_avx2(const double *a, const double *b,
                                   double *out, std::size_t count) {
    std::size_t i = 0;
    for (; i + 2 <= count; i += 2) {
        const __m256d left = _mm256_loadu_pd(a + 2 * i);
        const __m256d right = _mm256_loadu_pd(b + 2 * i);
        _mm256_storeu_pd(out + 2 * i, _mm256_add_pd(left, right));
    }
    for (; i < count; ++i) {
        out[2 * i] = a[2 * i] + b[2 * i];
        out[2 * i + 1] = a[2 * i + 1] + b[2 * i + 1];
    }
}

SKI_AVX2_TARGET void sub_c128_avx2(const double *a, const double *b,
                                   double *out, std::size_t count) {
    std::size_t i = 0;
    for (; i + 2 <= count; i += 2) {
        const __m256d left = _mm256_loadu_pd(a + 2 * i);
        const __m256d right = _mm256_loadu_pd(b + 2 * i);
        _mm256_storeu_pd(out + 2 * i, _mm256_sub_pd(left, right));
    }
    for (; i < count; ++i) {
        out[2 * i] = a[2 * i] - b[2 * i];
        out[2 * i + 1] = a[2 * i + 1] - b[2 * i + 1];
    }
}

SKI_AVX2_TARGET void mul_c128_avx2(const double *a, const double *b,
                                   double *out, std::size_t count) {
    std::size_t i = 0;
    for (; i + 2 <= count; i += 2) {
        const __m256d left = _mm256_loadu_pd(a + 2 * i);
        const __m256d right = _mm256_loadu_pd(b + 2 * i);
        _mm256_storeu_pd(out + 2 * i, simd_c128_mul_avx2(left, right));
    }
    for (; i < count; ++i) {
        const double ar = a[2 * i];
        const double ai = a[2 * i + 1];
        const double br = b[2 * i];
        const double bi = b[2 * i + 1];
        out[2 * i] = ar * br - ai * bi;
        out[2 * i + 1] = ar * bi + ai * br;
    }
}

SKI_AVX2_TARGET void div_c128_avx2(const double *a, const double *b,
                                   double *out, std::size_t count) {
    const __m256d zero = _mm256_setzero_pd();
    std::size_t i = 0;
    for (; i + 2 <= count; i += 2) {
        const __m256d left = _mm256_loadu_pd(a + 2 * i);
        const __m256d right = _mm256_loadu_pd(b + 2 * i);
        const __m256d numerator =
            simd_c128_mul_avx2(left, simd_c128_conj_avx2(right));
        const __m256d right_re = _mm256_unpacklo_pd(right, right);
        const __m256d right_im = _mm256_unpackhi_pd(right, right);
        const __m256d denominator =
            _mm256_add_pd(_mm256_mul_pd(right_re, right_re),
                          _mm256_mul_pd(right_im, right_im));
        const __m256d quotient = _mm256_div_pd(numerator, denominator);
        const __m256d nonzero =
            _mm256_cmp_pd(denominator, zero, _CMP_NEQ_UQ);
        _mm256_storeu_pd(out + 2 * i, _mm256_and_pd(quotient, nonzero));
    }
    for (; i < count; ++i) {
        const double ar = a[2 * i];
        const double ai = a[2 * i + 1];
        const double br = b[2 * i];
        const double bi = b[2 * i + 1];
        const double denominator = br * br + bi * bi;
        double real_value = 0.0;
        double imag_value = 0.0;
        if (denominator != 0.0) {
            real_value = (ar * br + ai * bi) / denominator;
            imag_value = (ai * br - ar * bi) / denominator;
        }
        out[2 * i] = real_value;
        out[2 * i + 1] = imag_value;
    }
}

SKI_AVX2_TARGET void conj_c64_avx2(const float *a, float *out,
                                   std::size_t count) {
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4)
        _mm256_storeu_ps(out + 2 * i,
                         simd_c64_conj_avx2(_mm256_loadu_ps(a + 2 * i)));
    for (; i < count; ++i) {
        out[2 * i] = a[2 * i];
        out[2 * i + 1] = -a[2 * i + 1];
    }
}

SKI_AVX2_TARGET void conj_c128_avx2(const double *a, double *out,
                                    std::size_t count) {
    std::size_t i = 0;
    for (; i + 2 <= count; i += 2)
        _mm256_storeu_pd(out + 2 * i,
                         simd_c128_conj_avx2(_mm256_loadu_pd(a + 2 * i)));
    for (; i < count; ++i) {
        out[2 * i] = a[2 * i];
        out[2 * i + 1] = -a[2 * i + 1];
    }
}

SKI_AVX2_TARGET bool any_zero_denom_c64_avx2(const float *b,
                                             std::size_t count) {
    const __m256 zero = _mm256_setzero_ps();
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        const __m256 values = _mm256_loadu_ps(b + 2 * i);
        const __m256 re = _mm256_moveldup_ps(values);
        const __m256 im = _mm256_movehdup_ps(values);
        const __m256 denominator =
            _mm256_add_ps(_mm256_mul_ps(re, re), _mm256_mul_ps(im, im));
        if (_mm256_movemask_ps(_mm256_cmp_ps(denominator, zero,
                                              _CMP_EQ_OQ)) != 0)
            return true;
    }
    for (; i < count; ++i) {
        const double re = static_cast<double>(b[2 * i]);
        const double im = static_cast<double>(b[2 * i + 1]);
        if (re * re + im * im == 0.0)
            return true;
    }
    return false;
}

SKI_AVX2_TARGET bool any_zero_denom_c128_avx2(const double *b,
                                              std::size_t count) {
    const __m256d zero = _mm256_setzero_pd();
    std::size_t i = 0;
    for (; i + 2 <= count; i += 2) {
        const __m256d values = _mm256_loadu_pd(b + 2 * i);
        const __m256d re = _mm256_unpacklo_pd(values, values);
        const __m256d im = _mm256_unpackhi_pd(values, values);
        const __m256d denominator =
            _mm256_add_pd(_mm256_mul_pd(re, re), _mm256_mul_pd(im, im));
        if (_mm256_movemask_pd(_mm256_cmp_pd(denominator, zero,
                                              _CMP_EQ_OQ)) != 0)
            return true;
    }
    for (; i < count; ++i) {
        const double re = b[2 * i];
        const double im = b[2 * i + 1];
        if (re * re + im * im == 0.0)
            return true;
    }
    return false;
}

SKI_AVX2_TARGET void from_parts_c64_avx2(const float *real,
                                          const float *imag, float *out,
                                          std::size_t count) {
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        const __m128 re = _mm_loadu_ps(real + i);
        const __m128 im = _mm_loadu_ps(imag + i);
        _mm_storeu_ps(out + 2 * i, _mm_unpacklo_ps(re, im));
        _mm_storeu_ps(out + 2 * i + 4, _mm_unpackhi_ps(re, im));
    }
    for (; i < count; ++i) {
        out[2 * i] = real[i];
        out[2 * i + 1] = imag[i];
    }
}

SKI_AVX2_TARGET void from_parts_c128_avx2(const double *real,
                                           const double *imag, double *out,
                                           std::size_t count) {
    std::size_t i = 0;
    for (; i + 2 <= count; i += 2) {
        const __m128d re = _mm_loadu_pd(real + i);
        const __m128d im = _mm_loadu_pd(imag + i);
        _mm_storeu_pd(out + 2 * i, _mm_unpacklo_pd(re, im));
        _mm_storeu_pd(out + 2 * i + 2, _mm_unpackhi_pd(re, im));
    }
    for (; i < count; ++i) {
        out[2 * i] = real[i];
        out[2 * i + 1] = imag[i];
    }
}

SKI_AVX2_TARGET void real_part_c64_avx2(const float *a, float *out,
                                         std::size_t count) {
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        const __m256 values = _mm256_loadu_ps(a + 2 * i);
        const __m128 low = _mm256_castps256_ps128(values);
        const __m128 high = _mm256_extractf128_ps(values, 1);
        _mm_storeu_ps(out + i,
                      _mm_shuffle_ps(low, high, _MM_SHUFFLE(2, 0, 2, 0)));
    }
    for (; i < count; ++i)
        out[i] = a[2 * i];
}

SKI_AVX2_TARGET void imag_part_c64_avx2(const float *a, float *out,
                                         std::size_t count) {
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        const __m256 values = _mm256_loadu_ps(a + 2 * i);
        const __m128 low = _mm256_castps256_ps128(values);
        const __m128 high = _mm256_extractf128_ps(values, 1);
        _mm_storeu_ps(out + i,
                      _mm_shuffle_ps(low, high, _MM_SHUFFLE(3, 1, 3, 1)));
    }
    for (; i < count; ++i)
        out[i] = a[2 * i + 1];
}

SKI_AVX2_TARGET void real_part_c128_avx2(const double *a, double *out,
                                          std::size_t count) {
    std::size_t i = 0;
    for (; i + 2 <= count; i += 2) {
        const __m256d values = _mm256_loadu_pd(a + 2 * i);
        const __m128d low = _mm256_castpd256_pd128(values);
        const __m128d high = _mm256_extractf128_pd(values, 1);
        _mm_storeu_pd(out + i, _mm_unpacklo_pd(low, high));
    }
    for (; i < count; ++i)
        out[i] = a[2 * i];
}

SKI_AVX2_TARGET void imag_part_c128_avx2(const double *a, double *out,
                                          std::size_t count) {
    std::size_t i = 0;
    for (; i + 2 <= count; i += 2) {
        const __m256d values = _mm256_loadu_pd(a + 2 * i);
        const __m128d low = _mm256_castpd256_pd128(values);
        const __m128d high = _mm256_extractf128_pd(values, 1);
        _mm_storeu_pd(out + i, _mm_unpackhi_pd(low, high));
    }
    for (; i < count; ++i)
        out[i] = a[2 * i + 1];
}

SKI_AVX2_FMA_TARGET void matmul_c64_avx2_fma(
    const float *a, const float *b, float *out, std::size_t m,
    std::size_t k, std::size_t n) {
    std::vector<double> row_re(n, 0.0);
    std::vector<double> row_im(n, 0.0);
    for (std::size_t i = 0; i < m; ++i) {
        std::fill(row_re.begin(), row_re.end(), 0.0);
        std::fill(row_im.begin(), row_im.end(), 0.0);
        for (std::size_t p = 0; p < k; ++p) {
            const double left_re = static_cast<double>(a[2 * (i * k + p)]);
            const double left_im =
                static_cast<double>(a[2 * (i * k + p) + 1]);
            const __m256d vr = _mm256_set1_pd(left_re);
            const __m256d vi = _mm256_set1_pd(left_im);
            const float *brow = b + 2 * p * n;
            std::size_t j = 0;
            for (; j + 4 <= n; j += 4) {
                const __m256 values = _mm256_loadu_ps(brow + 2 * j);
                const __m128 low = _mm256_castps256_ps128(values);
                const __m128 high = _mm256_extractf128_ps(values, 1);
                const __m128 b_re_f =
                    _mm_shuffle_ps(low, high, _MM_SHUFFLE(2, 0, 2, 0));
                const __m128 b_im_f =
                    _mm_shuffle_ps(low, high, _MM_SHUFFLE(3, 1, 3, 1));
                const __m256d bre = _mm256_cvtps_pd(b_re_f);
                const __m256d bim = _mm256_cvtps_pd(b_im_f);
                __m256d re = _mm256_loadu_pd(row_re.data() + j);
                __m256d im = _mm256_loadu_pd(row_im.data() + j);
                re = _mm256_fnmadd_pd(vi, bim, _mm256_fmadd_pd(vr, bre, re));
                im = _mm256_fmadd_pd(vr, bim, _mm256_fmadd_pd(vi, bre, im));
                _mm256_storeu_pd(row_re.data() + j, re);
                _mm256_storeu_pd(row_im.data() + j, im);
            }
            for (; j < n; ++j) {
                const double right_re = static_cast<double>(brow[2 * j]);
                const double right_im = static_cast<double>(brow[2 * j + 1]);
                row_re[j] += left_re * right_re - left_im * right_im;
                row_im[j] += left_re * right_im + left_im * right_re;
            }
        }
        float *target = out + 2 * i * n;
        std::size_t j = 0;
        for (; j + 4 <= n; j += 4) {
            const __m128 re_f = _mm256_cvtpd_ps(
                _mm256_loadu_pd(row_re.data() + j));
            const __m128 im_f = _mm256_cvtpd_ps(
                _mm256_loadu_pd(row_im.data() + j));
            _mm_storeu_ps(target + 2 * j, _mm_unpacklo_ps(re_f, im_f));
            _mm_storeu_ps(target + 2 * j + 4, _mm_unpackhi_ps(re_f, im_f));
        }
        for (; j < n; ++j) {
            target[2 * j] = static_cast<float>(row_re[j]);
            target[2 * j + 1] = static_cast<float>(row_im[j]);
        }
    }
}

SKI_AVX2_FMA_TARGET void matmul_c128_avx2_fma(
    const double *a, const double *b, double *out, std::size_t m,
    std::size_t k, std::size_t n) {
    std::vector<double> row_re(n, 0.0);
    std::vector<double> row_im(n, 0.0);
    for (std::size_t i = 0; i < m; ++i) {
        std::fill(row_re.begin(), row_re.end(), 0.0);
        std::fill(row_im.begin(), row_im.end(), 0.0);
        for (std::size_t p = 0; p < k; ++p) {
            const double left_re = a[2 * (i * k + p)];
            const double left_im = a[2 * (i * k + p) + 1];
            const __m256d vr = _mm256_set1_pd(left_re);
            const __m256d vi = _mm256_set1_pd(left_im);
            const double *brow = b + 2 * p * n;
            std::size_t j = 0;
            for (; j + 4 <= n; j += 4) {
                const double *source = brow + 2 * j;
                const __m256d b0 = _mm256_loadu_pd(source);
                const __m256d b1 = _mm256_loadu_pd(source + 4);
                const __m256d bre = _mm256_permute4x64_pd(
                    _mm256_unpacklo_pd(b0, b1), 0xD8);
                const __m256d bim = _mm256_permute4x64_pd(
                    _mm256_unpackhi_pd(b0, b1), 0xD8);
                __m256d re = _mm256_loadu_pd(row_re.data() + j);
                __m256d im = _mm256_loadu_pd(row_im.data() + j);
                re = _mm256_fnmadd_pd(vi, bim, _mm256_fmadd_pd(vr, bre, re));
                im = _mm256_fmadd_pd(vr, bim, _mm256_fmadd_pd(vi, bre, im));
                _mm256_storeu_pd(row_re.data() + j, re);
                _mm256_storeu_pd(row_im.data() + j, im);
            }
            for (; j < n; ++j) {
                const double right_re = brow[2 * j];
                const double right_im = brow[2 * j + 1];
                row_re[j] += left_re * right_re - left_im * right_im;
                row_im[j] += left_re * right_im + left_im * right_re;
            }
        }
        double *target = out + 2 * i * n;
        std::size_t j = 0;
        for (; j + 4 <= n; j += 4) {
            const __m256d re = _mm256_loadu_pd(row_re.data() + j);
            const __m256d im = _mm256_loadu_pd(row_im.data() + j);
            const __m256d lo = _mm256_unpacklo_pd(re, im);
            const __m256d hi = _mm256_unpackhi_pd(re, im);
            _mm256_storeu_pd(target + 2 * j,
                             _mm256_permute2f128_pd(lo, hi, 0x20));
            _mm256_storeu_pd(target + 2 * j + 4,
                             _mm256_permute2f128_pd(lo, hi, 0x31));
        }
        for (; j < n; ++j) {
            target[2 * j] = row_re[j];
            target[2 * j + 1] = row_im[j];
        }
    }
}

SKI_AVX2_TARGET inline double avx2_reduce_add_pd(__m256d value) {
    const __m128d low = _mm256_castpd256_pd128(value);
    const __m128d high = _mm256_extractf128_pd(value, 1);
    const __m128d sum = _mm_add_pd(low, high);
    return _mm_cvtsd_f64(_mm_add_sd(sum, _mm_unpackhi_pd(sum, sum)));
}

SKI_AVX2_TARGET void jacobi_dots_f64_avx2(const double *x, const double *y,
                                          std::size_t count, double *xx,
                                          double *yy, double *xy) {
    __m256d sum_xx = _mm256_setzero_pd();
    __m256d sum_yy = _mm256_setzero_pd();
    __m256d sum_xy = _mm256_setzero_pd();
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        const __m256d vx = _mm256_loadu_pd(x + i);
        const __m256d vy = _mm256_loadu_pd(y + i);
        sum_xx = _mm256_add_pd(sum_xx, _mm256_mul_pd(vx, vx));
        sum_yy = _mm256_add_pd(sum_yy, _mm256_mul_pd(vy, vy));
        sum_xy = _mm256_add_pd(sum_xy, _mm256_mul_pd(vx, vy));
    }
    double dot_xx = avx2_reduce_add_pd(sum_xx);
    double dot_yy = avx2_reduce_add_pd(sum_yy);
    double dot_xy = avx2_reduce_add_pd(sum_xy);
    for (; i < count; ++i) {
        dot_xx += x[i] * x[i];
        dot_yy += y[i] * y[i];
        dot_xy += x[i] * y[i];
    }
    *xx = dot_xx;
    *yy = dot_yy;
    *xy = dot_xy;
}

SKI_AVX2_TARGET void jacobi_rotate_f64_avx2(double *x, double *y,
                                            std::size_t count, double c,
                                            double s) {
    const __m256d vc = _mm256_set1_pd(c);
    const __m256d vs = _mm256_set1_pd(s);
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        const __m256d vx = _mm256_loadu_pd(x + i);
        const __m256d vy = _mm256_loadu_pd(y + i);
        _mm256_storeu_pd(x + i,
                         _mm256_sub_pd(_mm256_mul_pd(vc, vx),
                                       _mm256_mul_pd(vs, vy)));
        _mm256_storeu_pd(y + i,
                         _mm256_add_pd(_mm256_mul_pd(vs, vx),
                                       _mm256_mul_pd(vc, vy)));
    }
    for (; i < count; ++i) {
        const double vx = x[i];
        const double vy = y[i];
        x[i] = c * vx - s * vy;
        y[i] = s * vx + c * vy;
    }
}

SKI_AVX2_TARGET double max_abs_f32_avx2(const float *a, std::size_t count) {
    const __m256 sign = _mm256_set1_ps(-0.0f);
    __m256 accumulator = _mm256_setzero_ps();
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8) {
        const __m256 values = _mm256_loadu_ps(a + i);
        accumulator =
            _mm256_max_ps(accumulator, _mm256_andnot_ps(sign, values));
    }
    float lanes[8];
    _mm256_storeu_ps(lanes, accumulator);
    double maximum = 0.0;
    for (float value : lanes)
        maximum = std::fmax(maximum, static_cast<double>(value));
    for (; i < count; ++i)
        maximum = std::fmax(maximum, std::fabs(static_cast<double>(a[i])));
    return maximum;
}

SKI_AVX2_TARGET double max_abs_f64_avx2(const double *a, std::size_t count) {
    const __m256d sign = _mm256_set1_pd(-0.0);
    __m256d accumulator = _mm256_setzero_pd();
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        const __m256d values = _mm256_loadu_pd(a + i);
        accumulator =
            _mm256_max_pd(accumulator, _mm256_andnot_pd(sign, values));
    }
    double lanes[4];
    _mm256_storeu_pd(lanes, accumulator);
    double maximum = 0.0;
    for (double value : lanes)
        maximum = std::fmax(maximum, value);
    for (; i < count; ++i)
        maximum = std::fmax(maximum, std::fabs(a[i]));
    return maximum;
}

SKI_AVX2_TARGET void max_abs_axis_f32_avx2(const float *a, std::size_t outer,
                                           std::size_t axis,
                                           double *max_out) {
    const __m256 sign = _mm256_set1_ps(-0.0f);
    std::size_t j = 0;
    for (; j + 8 <= axis; j += 8) {
        __m256 accumulator = _mm256_setzero_ps();
        for (std::size_t o = 0; o < outer; ++o) {
            const __m256 values = _mm256_loadu_ps(a + o * axis + j);
            accumulator = _mm256_max_ps(
                accumulator, _mm256_andnot_ps(sign, values));
        }
        float lanes[8];
        _mm256_storeu_ps(lanes, accumulator);
        for (std::size_t k = 0; k < 8; ++k)
            max_out[j + k] = static_cast<double>(lanes[k]);
    }
    for (; j < axis; ++j) {
        double maximum = 0.0;
        for (std::size_t o = 0; o < outer; ++o)
            maximum =
                std::fmax(maximum,
                          std::fabs(static_cast<double>(a[o * axis + j])));
        max_out[j] = maximum;
    }
}

SKI_AVX2_TARGET void max_abs_axis_f64_avx2(const double *a,
                                           std::size_t outer,
                                           std::size_t axis,
                                           double *max_out) {
    const __m256d sign = _mm256_set1_pd(-0.0);
    std::size_t j = 0;
    for (; j + 4 <= axis; j += 4) {
        __m256d accumulator = _mm256_setzero_pd();
        for (std::size_t o = 0; o < outer; ++o) {
            const __m256d values = _mm256_loadu_pd(a + o * axis + j);
            accumulator = _mm256_max_pd(
                accumulator, _mm256_andnot_pd(sign, values));
        }
        double lanes[4];
        _mm256_storeu_pd(lanes, accumulator);
        for (std::size_t k = 0; k < 4; ++k)
            max_out[j + k] = lanes[k];
    }
    for (; j < axis; ++j) {
        double maximum = 0.0;
        for (std::size_t o = 0; o < outer; ++o)
            maximum = std::fmax(maximum, std::fabs(a[o * axis + j]));
        max_out[j] = maximum;
    }
}

SKI_AVX2_TARGET inline __m128i quantize_i8x4_avx2(__m256d scaled,
                                                   int qmax) {
    const __m256d sign_mask = _mm256_set1_pd(-0.0);
    const __m256d half = _mm256_set1_pd(0.5);
    const __m256d one = _mm256_set1_pd(1.0);
    const __m256d truncated =
        _mm256_round_pd(scaled, _MM_FROUND_TO_ZERO | _MM_FROUND_NO_EXC);
    const __m256d fraction = _mm256_sub_pd(scaled, truncated);
    const __m256d abs_fraction = _mm256_andnot_pd(sign_mask, fraction);
    const __m256d round_away =
        _mm256_cmp_pd(abs_fraction, half, _CMP_GE_OQ);
    const __m256d signed_one =
        _mm256_or_pd(_mm256_and_pd(scaled, sign_mask), one);
    const __m256d rounded = _mm256_add_pd(
        truncated, _mm256_and_pd(signed_one, round_away));
    const __m256d limit = _mm256_set1_pd(static_cast<double>(qmax));
    const __m256d neg_limit = _mm256_set1_pd(-static_cast<double>(qmax));
    const __m256d clamped =
        _mm256_max_pd(neg_limit, _mm256_min_pd(limit, rounded));
    const __m128i ints = _mm256_cvttpd_epi32(clamped);
    const __m128i int16 = _mm_packs_epi32(ints, ints);
    return _mm_packs_epi16(int16, int16);
}

SKI_AVX2_TARGET void quantize_i8_f32_avx2(const float *a, std::int8_t *out,
                                          std::size_t count, double scale,
                                          int qmax) {
    const __m256d vscale = _mm256_set1_pd(scale);
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        const __m256d values =
            _mm256_cvtps_pd(_mm_loadu_ps(a + i));
        const __m128i packed =
            quantize_i8x4_avx2(_mm256_div_pd(values, vscale), qmax);
        const std::int32_t bytes = _mm_cvtsi128_si32(packed);
        std::memcpy(out + i, &bytes, 4);
    }
    for (; i < count; ++i) {
        long long code = static_cast<long long>(
            std::llround(static_cast<double>(a[i]) / scale));
        if (code > qmax)
            code = qmax;
        if (code < -qmax)
            code = -qmax;
        out[i] = static_cast<std::int8_t>(code);
    }
}

SKI_AVX2_TARGET void quantize_i8_f64_avx2(const double *a, std::int8_t *out,
                                          std::size_t count, double scale,
                                          int qmax) {
    const __m256d vscale = _mm256_set1_pd(scale);
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        const __m256d values = _mm256_loadu_pd(a + i);
        const __m128i packed =
            quantize_i8x4_avx2(_mm256_div_pd(values, vscale), qmax);
        const std::int32_t bytes = _mm_cvtsi128_si32(packed);
        std::memcpy(out + i, &bytes, 4);
    }
    for (; i < count; ++i) {
        long long code = static_cast<long long>(
            std::llround(a[i] / scale));
        if (code > qmax)
            code = qmax;
        if (code < -qmax)
            code = -qmax;
        out[i] = static_cast<std::int8_t>(code);
    }
}

SKI_AVX2_TARGET void quantize_i8_axis_f32_avx2(
    const float *a, std::int8_t *out, std::size_t outer, std::size_t axis,
    const double *scales, int qmax) {
    for (std::size_t o = 0; o < outer; ++o) {
        const float *row = a + o * axis;
        std::int8_t *target = out + o * axis;
        std::size_t j = 0;
        for (; j + 4 <= axis; j += 4) {
            const __m256d values =
                _mm256_cvtps_pd(_mm_loadu_ps(row + j));
            const __m256d vscale = _mm256_loadu_pd(scales + j);
            const __m128i packed =
                quantize_i8x4_avx2(_mm256_div_pd(values, vscale), qmax);
            const std::int32_t bytes = _mm_cvtsi128_si32(packed);
            std::memcpy(target + j, &bytes, 4);
        }
        for (; j < axis; ++j) {
            long long code = static_cast<long long>(
                std::llround(static_cast<double>(row[j]) / scales[j]));
            if (code > qmax)
                code = qmax;
            if (code < -qmax)
                code = -qmax;
            target[j] = static_cast<std::int8_t>(code);
        }
    }
}

SKI_AVX2_TARGET void quantize_i8_axis_f64_avx2(
    const double *a, std::int8_t *out, std::size_t outer, std::size_t axis,
    const double *scales, int qmax) {
    for (std::size_t o = 0; o < outer; ++o) {
        const double *row = a + o * axis;
        std::int8_t *target = out + o * axis;
        std::size_t j = 0;
        for (; j + 4 <= axis; j += 4) {
            const __m256d values = _mm256_loadu_pd(row + j);
            const __m256d vscale = _mm256_loadu_pd(scales + j);
            const __m128i packed =
                quantize_i8x4_avx2(_mm256_div_pd(values, vscale), qmax);
            const std::int32_t bytes = _mm_cvtsi128_si32(packed);
            std::memcpy(target + j, &bytes, 4);
        }
        for (; j < axis; ++j) {
            long long code = static_cast<long long>(
                std::llround(row[j] / scales[j]));
            if (code > qmax)
                code = qmax;
            if (code < -qmax)
                code = -qmax;
            target[j] = static_cast<std::int8_t>(code);
        }
    }
}

SKI_AVX2_TARGET void dequantize_i8_f32_avx2(const std::int8_t *a,
                                             float *out,
                                             std::size_t count,
                                             double scale) {
    const __m256d vscale = _mm256_set1_pd(scale);
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8) {
        const __m128i bytes = _mm_loadl_epi64(
            reinterpret_cast<const __m128i *>(a + i));
        const __m256i wide = _mm256_cvtepi8_epi32(bytes);
        const __m256d low =
            _mm256_mul_pd(_mm256_cvtepi32_pd(_mm256_castsi256_si128(wide)),
                          vscale);
        const __m256d high = _mm256_mul_pd(
            _mm256_cvtepi32_pd(_mm256_extracti128_si256(wide, 1)), vscale);
        _mm_storeu_ps(out + i, _mm256_cvtpd_ps(low));
        _mm_storeu_ps(out + i + 4, _mm256_cvtpd_ps(high));
    }
    for (; i < count; ++i)
        out[i] = static_cast<float>(
            static_cast<double>(a[i]) * scale);
}

SKI_AVX2_TARGET void dequantize_i8_f64_avx2(const std::int8_t *a,
                                             double *out,
                                             std::size_t count,
                                             double scale) {
    const __m256d vscale = _mm256_set1_pd(scale);
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8) {
        const __m128i bytes = _mm_loadl_epi64(
            reinterpret_cast<const __m128i *>(a + i));
        const __m256i wide = _mm256_cvtepi8_epi32(bytes);
        const __m256d low =
            _mm256_mul_pd(_mm256_cvtepi32_pd(_mm256_castsi256_si128(wide)),
                          vscale);
        const __m256d high = _mm256_mul_pd(
            _mm256_cvtepi32_pd(_mm256_extracti128_si256(wide, 1)), vscale);
        _mm256_storeu_pd(out + i, low);
        _mm256_storeu_pd(out + i + 4, high);
    }
    for (; i < count; ++i)
        out[i] = static_cast<double>(a[i]) * scale;
}

SKI_AVX2_TARGET void dequantize_i32_f32_avx2(const std::int32_t *a,
                                              float *out,
                                              std::size_t count,
                                              double scale) {
    const __m256d vscale = _mm256_set1_pd(scale);
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        const __m128i values = _mm_loadu_si128(
            reinterpret_cast<const __m128i *>(a + i));
        const __m256d scaled =
            _mm256_mul_pd(_mm256_cvtepi32_pd(values), vscale);
        _mm_storeu_ps(out + i, _mm256_cvtpd_ps(scaled));
    }
    for (; i < count; ++i)
        out[i] = static_cast<float>(
            static_cast<double>(a[i]) * scale);
}

SKI_AVX2_TARGET void dequantize_i32_f64_avx2(const std::int32_t *a,
                                              double *out,
                                              std::size_t count,
                                              double scale) {
    const __m256d vscale = _mm256_set1_pd(scale);
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        const __m128i values = _mm_loadu_si128(
            reinterpret_cast<const __m128i *>(a + i));
        const __m256d scaled =
            _mm256_mul_pd(_mm256_cvtepi32_pd(values), vscale);
        _mm256_storeu_pd(out + i, scaled);
    }
    for (; i < count; ++i)
        out[i] = static_cast<double>(a[i]) * scale;
}

SKI_AVX2_TARGET void dequantize_axis_i8_f32_avx2(
    const std::int8_t *a, float *out, std::size_t outer, std::size_t axis,
    const double *scales) {
    for (std::size_t o = 0; o < outer; ++o) {
        const std::int8_t *row = a + o * axis;
        float *target = out + o * axis;
        std::size_t j = 0;
        for (; j + 8 <= axis; j += 8) {
            const __m128i bytes = _mm_loadl_epi64(
                reinterpret_cast<const __m128i *>(row + j));
            const __m256i wide = _mm256_cvtepi8_epi32(bytes);
            const __m256d low = _mm256_mul_pd(
                _mm256_cvtepi32_pd(_mm256_castsi256_si128(wide)),
                _mm256_loadu_pd(scales + j));
            const __m256d high = _mm256_mul_pd(
                _mm256_cvtepi32_pd(_mm256_extracti128_si256(wide, 1)),
                _mm256_loadu_pd(scales + j + 4));
            _mm_storeu_ps(target + j, _mm256_cvtpd_ps(low));
            _mm_storeu_ps(target + j + 4, _mm256_cvtpd_ps(high));
        }
        for (; j < axis; ++j)
            target[j] = static_cast<float>(
                static_cast<double>(row[j]) * scales[j]);
    }
}

SKI_AVX2_TARGET void dequantize_axis_i8_f64_avx2(
    const std::int8_t *a, double *out, std::size_t outer, std::size_t axis,
    const double *scales) {
    for (std::size_t o = 0; o < outer; ++o) {
        const std::int8_t *row = a + o * axis;
        double *target = out + o * axis;
        std::size_t j = 0;
        for (; j + 8 <= axis; j += 8) {
            const __m128i bytes = _mm_loadl_epi64(
                reinterpret_cast<const __m128i *>(row + j));
            const __m256i wide = _mm256_cvtepi8_epi32(bytes);
            const __m256d low = _mm256_mul_pd(
                _mm256_cvtepi32_pd(_mm256_castsi256_si128(wide)),
                _mm256_loadu_pd(scales + j));
            const __m256d high = _mm256_mul_pd(
                _mm256_cvtepi32_pd(_mm256_extracti128_si256(wide, 1)),
                _mm256_loadu_pd(scales + j + 4));
            _mm256_storeu_pd(target + j, low);
            _mm256_storeu_pd(target + j + 4, high);
        }
        for (; j < axis; ++j)
            target[j] = static_cast<double>(row[j]) * scales[j];
    }
}

SKI_AVX2_TARGET void dequantize_axis_i32_f32_avx2(
    const std::int32_t *a, float *out, std::size_t outer, std::size_t axis,
    const double *scales) {
    for (std::size_t o = 0; o < outer; ++o) {
        const std::int32_t *row = a + o * axis;
        float *target = out + o * axis;
        std::size_t j = 0;
        for (; j + 4 <= axis; j += 4) {
            const __m128i values = _mm_loadu_si128(
                reinterpret_cast<const __m128i *>(row + j));
            const __m256d scaled = _mm256_mul_pd(
                _mm256_cvtepi32_pd(values), _mm256_loadu_pd(scales + j));
            _mm_storeu_ps(target + j, _mm256_cvtpd_ps(scaled));
        }
        for (; j < axis; ++j)
            target[j] = static_cast<float>(
                static_cast<double>(row[j]) * scales[j]);
    }
}

SKI_AVX2_TARGET void dequantize_axis_i32_f64_avx2(
    const std::int32_t *a, double *out, std::size_t outer, std::size_t axis,
    const double *scales) {
    for (std::size_t o = 0; o < outer; ++o) {
        const std::int32_t *row = a + o * axis;
        double *target = out + o * axis;
        std::size_t j = 0;
        for (; j + 4 <= axis; j += 4) {
            const __m128i values = _mm_loadu_si128(
                reinterpret_cast<const __m128i *>(row + j));
            const __m256d scaled = _mm256_mul_pd(
                _mm256_cvtepi32_pd(values), _mm256_loadu_pd(scales + j));
            _mm256_storeu_pd(target + j, scaled);
        }
        for (; j < axis; ++j)
            target[j] = static_cast<double>(row[j]) * scales[j];
    }
}

SKI_AVX2_TARGET void scale_bias_i32_f32_avx2(
    const std::int32_t *a, float *out, std::size_t count, double scale,
    double bias, bool has_bias) {
    const __m256d vscale = _mm256_set1_pd(scale);
    const __m256d vbias = _mm256_set1_pd(bias);
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        const __m128i values = _mm_loadu_si128(
            reinterpret_cast<const __m128i *>(a + i));
        __m256d scaled =
            _mm256_mul_pd(_mm256_cvtepi32_pd(values), vscale);
        if (has_bias)
            scaled = _mm256_add_pd(scaled, vbias);
        _mm_storeu_ps(out + i, _mm256_cvtpd_ps(scaled));
    }
    for (; i < count; ++i) {
        double value = static_cast<double>(a[i]) * scale;
        if (has_bias)
            value += bias;
        out[i] = static_cast<float>(value);
    }
}

SKI_AVX2_TARGET void scale_bias_i32_f64_avx2(
    const std::int32_t *a, double *out, std::size_t count, double scale,
    double bias, bool has_bias) {
    const __m256d vscale = _mm256_set1_pd(scale);
    const __m256d vbias = _mm256_set1_pd(bias);
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        const __m128i values = _mm_loadu_si128(
            reinterpret_cast<const __m128i *>(a + i));
        __m256d scaled =
            _mm256_mul_pd(_mm256_cvtepi32_pd(values), vscale);
        if (has_bias)
            scaled = _mm256_add_pd(scaled, vbias);
        _mm256_storeu_pd(out + i, scaled);
    }
    for (; i < count; ++i) {
        double value = static_cast<double>(a[i]) * scale;
        if (has_bias)
            value += bias;
        out[i] = value;
    }
}

SKI_AVX2_TARGET void scale_bias_i32_cols_f32_avx2(
    const std::int32_t *a, float *out, std::size_t rows, std::size_t cols,
    const double *scales, const double *bias) {
    const bool has_bias = bias != nullptr;
    for (std::size_t i = 0; i < rows; ++i) {
        const std::int32_t *row = a + i * cols;
        float *target = out + i * cols;
        std::size_t j = 0;
        for (; j + 4 <= cols; j += 4) {
            const __m128i values = _mm_loadu_si128(
                reinterpret_cast<const __m128i *>(row + j));
            __m256d scaled = _mm256_mul_pd(
                _mm256_cvtepi32_pd(values), _mm256_loadu_pd(scales + j));
            if (has_bias)
                scaled = _mm256_add_pd(scaled, _mm256_loadu_pd(bias + j));
            _mm_storeu_ps(target + j, _mm256_cvtpd_ps(scaled));
        }
        for (; j < cols; ++j) {
            double value = static_cast<double>(row[j]) * scales[j];
            if (has_bias)
                value += bias[j];
            target[j] = static_cast<float>(value);
        }
    }
}

SKI_AVX2_TARGET void scale_bias_i32_cols_f64_avx2(
    const std::int32_t *a, double *out, std::size_t rows, std::size_t cols,
    const double *scales, const double *bias) {
    const bool has_bias = bias != nullptr;
    for (std::size_t i = 0; i < rows; ++i) {
        const std::int32_t *row = a + i * cols;
        double *target = out + i * cols;
        std::size_t j = 0;
        for (; j + 4 <= cols; j += 4) {
            const __m128i values = _mm_loadu_si128(
                reinterpret_cast<const __m128i *>(row + j));
            __m256d scaled = _mm256_mul_pd(
                _mm256_cvtepi32_pd(values), _mm256_loadu_pd(scales + j));
            if (has_bias)
                scaled = _mm256_add_pd(scaled, _mm256_loadu_pd(bias + j));
            _mm256_storeu_pd(target + j, scaled);
        }
        for (; j < cols; ++j) {
            double value = static_cast<double>(row[j]) * scales[j];
            if (has_bias)
                value += bias[j];
            target[j] = value;
        }
    }
}

SKI_AVX2_TARGET bool binary_i8_avx2(const std::int8_t *a,
                                     const std::int8_t *b, std::int8_t *out,
                                     std::size_t count, int op) {
    const __m256i minimum = _mm256_set1_epi32(-128);
    const __m256i maximum = _mm256_set1_epi32(127);
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8) {
        const __m128i left_bytes = _mm_loadl_epi64(
            reinterpret_cast<const __m128i *>(a + i));
        const __m128i right_bytes = _mm_loadl_epi64(
            reinterpret_cast<const __m128i *>(b + i));
        const __m256i left = _mm256_cvtepi8_epi32(left_bytes);
        const __m256i right = _mm256_cvtepi8_epi32(right_bytes);
        __m256i result;
        switch (static_cast<tensor_binary_kind>(op)) {
            case TENSOR_ADD:
                result = _mm256_add_epi32(left, right);
                break;
            case TENSOR_SUB:
                result = _mm256_sub_epi32(left, right);
                break;
            case TENSOR_MUL:
                result = _mm256_mullo_epi32(left, right);
                break;
            default:
                return false;
        }
        const __m256i underflow =
            _mm256_cmpgt_epi32(minimum, result);
        const __m256i overflow =
            _mm256_cmpgt_epi32(result, maximum);
        const __m256i bad = _mm256_or_si256(underflow, overflow);
        if (!_mm256_testz_si256(bad, bad))
            return false;
        const __m128i low = _mm256_castsi256_si128(result);
        const __m128i high = _mm256_extracti128_si256(result, 1);
        const __m128i p16 = _mm_packs_epi32(low, high);
        const __m128i p8 = _mm_packs_epi16(p16, p16);
        _mm_storel_epi64(reinterpret_cast<__m128i *>(out + i), p8);
    }
    return binary_integer_scalar(a + i, b + i, out + i, count - i, op,
                                 -128, 127);
}

SKI_AVX2_TARGET bool binary_u8_avx2(const std::uint8_t *a,
                                     const std::uint8_t *b, std::uint8_t *out,
                                     std::size_t count, int op) {
    const __m256i minimum = _mm256_setzero_si256();
    const __m256i maximum = _mm256_set1_epi32(255);
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8) {
        const __m128i left_bytes = _mm_loadl_epi64(
            reinterpret_cast<const __m128i *>(a + i));
        const __m128i right_bytes = _mm_loadl_epi64(
            reinterpret_cast<const __m128i *>(b + i));
        const __m256i left = _mm256_cvtepu8_epi32(left_bytes);
        const __m256i right = _mm256_cvtepu8_epi32(right_bytes);
        __m256i result;
        switch (static_cast<tensor_binary_kind>(op)) {
            case TENSOR_ADD:
                result = _mm256_add_epi32(left, right);
                break;
            case TENSOR_SUB:
                result = _mm256_sub_epi32(left, right);
                break;
            case TENSOR_MUL:
                result = _mm256_mullo_epi32(left, right);
                break;
            default:
                return false;
        }
        const __m256i underflow =
            _mm256_cmpgt_epi32(minimum, result);
        const __m256i overflow =
            _mm256_cmpgt_epi32(result, maximum);
        const __m256i bad = _mm256_or_si256(underflow, overflow);
        if (!_mm256_testz_si256(bad, bad))
            return false;
        const __m128i low = _mm256_castsi256_si128(result);
        const __m128i high = _mm256_extracti128_si256(result, 1);
        const __m128i p16 = _mm_packs_epi32(low, high);
        const __m128i p8 = _mm_packus_epi16(p16, p16);
        _mm_storel_epi64(reinterpret_cast<__m128i *>(out + i), p8);
    }
    return binary_integer_scalar(a + i, b + i, out + i, count - i, op, 0, 255);
}

SKI_AVX2_TARGET bool scale_i8_avx2(const std::int8_t *a, std::int8_t *out,
                                   std::size_t count, std::int64_t factor) {
    if (factor < -16777215 || factor > 16777215)
        return scale_integer_scalar(a, out, count, factor, -128, 127);
    const __m256i vfactor =
        _mm256_set1_epi32(static_cast<int>(factor));
    const __m256i minimum = _mm256_set1_epi32(-128);
    const __m256i maximum = _mm256_set1_epi32(127);
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8) {
        const __m128i bytes = _mm_loadl_epi64(
            reinterpret_cast<const __m128i *>(a + i));
        const __m256i values = _mm256_cvtepi8_epi32(bytes);
        const __m256i result = _mm256_mullo_epi32(values, vfactor);
        const __m256i underflow = _mm256_cmpgt_epi32(minimum, result);
        const __m256i overflow = _mm256_cmpgt_epi32(result, maximum);
        const __m256i bad = _mm256_or_si256(underflow, overflow);
        if (!_mm256_testz_si256(bad, bad))
            return false;
        const __m128i low = _mm256_castsi256_si128(result);
        const __m128i high = _mm256_extracti128_si256(result, 1);
        const __m128i p16 = _mm_packs_epi32(low, high);
        const __m128i p8 = _mm_packs_epi16(p16, p16);
        _mm_storel_epi64(reinterpret_cast<__m128i *>(out + i), p8);
    }
    return scale_integer_scalar(a + i, out + i, count - i, factor, -128, 127);
}

SKI_AVX2_TARGET bool scale_u8_avx2(const std::uint8_t *a,
                                   std::uint8_t *out, std::size_t count,
                                   std::int64_t factor) {
    if (factor < -8421504 || factor > 8421504)
        return scale_integer_scalar(a, out, count, factor, 0, 255);
    const __m256i vfactor =
        _mm256_set1_epi32(static_cast<int>(factor));
    const __m256i minimum = _mm256_setzero_si256();
    const __m256i maximum = _mm256_set1_epi32(255);
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8) {
        const __m128i bytes = _mm_loadl_epi64(
            reinterpret_cast<const __m128i *>(a + i));
        const __m256i values = _mm256_cvtepu8_epi32(bytes);
        const __m256i result = _mm256_mullo_epi32(values, vfactor);
        const __m256i underflow = _mm256_cmpgt_epi32(minimum, result);
        const __m256i overflow = _mm256_cmpgt_epi32(result, maximum);
        const __m256i bad = _mm256_or_si256(underflow, overflow);
        if (!_mm256_testz_si256(bad, bad))
            return false;
        const __m128i low = _mm256_castsi256_si128(result);
        const __m128i high = _mm256_extracti128_si256(result, 1);
        const __m128i p16 = _mm_packs_epi32(low, high);
        const __m128i p8 = _mm_packus_epi16(p16, p16);
        _mm_storel_epi64(reinterpret_cast<__m128i *>(out + i), p8);
    }
    return scale_integer_scalar(a + i, out + i, count - i, factor, 0, 255);
}

#endif // SKI_TENSOR_AVX2

#if SKI_TENSOR_NEON

void add_f32(const float *a, const float *b, float *out, std::size_t count) {
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4)
        vst1q_f32(out + i, vaddq_f32(vld1q_f32(a + i), vld1q_f32(b + i)));
    for (; i < count; ++i)
        out[i] = a[i] + b[i];
}

void add_f64(const double *a, const double *b, double *out,
             std::size_t count) {
    std::size_t i = 0;
    for (; i + 2 <= count; i += 2)
        vst1q_f64(out + i, vaddq_f64(vld1q_f64(a + i), vld1q_f64(b + i)));
    for (; i < count; ++i)
        out[i] = a[i] + b[i];
}

void sub_f32(const float *a, const float *b, float *out, std::size_t count) {
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4)
        vst1q_f32(out + i, vsubq_f32(vld1q_f32(a + i), vld1q_f32(b + i)));
    for (; i < count; ++i)
        out[i] = a[i] - b[i];
}

void sub_f64(const double *a, const double *b, double *out,
             std::size_t count) {
    std::size_t i = 0;
    for (; i + 2 <= count; i += 2)
        vst1q_f64(out + i, vsubq_f64(vld1q_f64(a + i), vld1q_f64(b + i)));
    for (; i < count; ++i)
        out[i] = a[i] - b[i];
}

void mul_f32(const float *a, const float *b, float *out, std::size_t count) {
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4)
        vst1q_f32(out + i, vmulq_f32(vld1q_f32(a + i), vld1q_f32(b + i)));
    for (; i < count; ++i)
        out[i] = a[i] * b[i];
}

void mul_f64(const double *a, const double *b, double *out,
             std::size_t count) {
    std::size_t i = 0;
    for (; i + 2 <= count; i += 2)
        vst1q_f64(out + i, vmulq_f64(vld1q_f64(a + i), vld1q_f64(b + i)));
    for (; i < count; ++i)
        out[i] = a[i] * b[i];
}

void div_f32(const float *a, const float *b, float *out, std::size_t count) {
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4)
        vst1q_f32(out + i, vdivq_f32(vld1q_f32(a + i), vld1q_f32(b + i)));
    for (; i < count; ++i)
        out[i] = a[i] / b[i];
}

void div_f64(const double *a, const double *b, double *out,
             std::size_t count) {
    std::size_t i = 0;
    for (; i + 2 <= count; i += 2)
        vst1q_f64(out + i, vdivq_f64(vld1q_f64(a + i), vld1q_f64(b + i)));
    for (; i < count; ++i)
        out[i] = a[i] / b[i];
}

void scale_f32(const float *a, float factor, float *out, std::size_t count) {
    const float32x4_t factor_vector = vdupq_n_f32(factor);
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4)
        vst1q_f32(out + i, vmulq_f32(vld1q_f32(a + i), factor_vector));
    for (; i < count; ++i)
        out[i] = a[i] * factor;
}

void scale_f64(const double *a, double factor, double *out,
               std::size_t count) {
    const float64x2_t factor_vector = vdupq_n_f64(factor);
    std::size_t i = 0;
    for (; i + 2 <= count; i += 2)
        vst1q_f64(out + i, vmulq_f64(vld1q_f64(a + i), factor_vector));
    for (; i < count; ++i)
        out[i] = a[i] * factor;
}

void unary_f32(const float *a, float *out, std::size_t count, int op) {
    std::size_t i = 0;
    if (static_cast<tensor_unary_op>(op) == TENSOR_UNARY_ABS) {
        for (; i + 4 <= count; i += 4)
            vst1q_f32(out + i, vabsq_f32(vld1q_f32(a + i)));
        for (; i < count; ++i)
            out[i] = std::fabs(a[i]);
        return;
    }
    for (; i + 4 <= count; i += 4)
        vst1q_f32(out + i, vsqrtq_f32(vld1q_f32(a + i)));
    for (; i < count; ++i)
        out[i] = std::sqrt(a[i]);
}

void unary_f64(const double *a, double *out, std::size_t count, int op) {
    std::size_t i = 0;
    if (static_cast<tensor_unary_op>(op) == TENSOR_UNARY_ABS) {
        for (; i + 2 <= count; i += 2)
            vst1q_f64(out + i, vabsq_f64(vld1q_f64(a + i)));
        for (; i < count; ++i)
            out[i] = std::fabs(a[i]);
        return;
    }
    for (; i + 2 <= count; i += 2)
        vst1q_f64(out + i, vsqrtq_f64(vld1q_f64(a + i)));
    for (; i < count; ++i)
        out[i] = std::sqrt(a[i]);
}

void clamp_f32(const float *a, float *out, std::size_t count, bool has_min,
               float min_value, bool has_max, float max_value) {
    const float32x4_t low = vdupq_n_f32(min_value);
    const float32x4_t high = vdupq_n_f32(max_value);
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        float32x4_t values = vld1q_f32(a + i);
        if (has_min) {
            const uint32x4_t mask = vcltq_f32(values, low);
            values = vbslq_f32(mask, low, values);
        }
        if (has_max) {
            const uint32x4_t mask = vcgtq_f32(values, high);
            values = vbslq_f32(mask, high, values);
        }
        vst1q_f32(out + i, values);
    }
    for (; i < count; ++i) {
        float value = a[i];
        if (has_min && value < min_value)
            value = min_value;
        if (has_max && value > max_value)
            value = max_value;
        out[i] = value;
    }
}

void clamp_f64(const double *a, double *out, std::size_t count, bool has_min,
               double min_value, bool has_max, double max_value) {
    const float64x2_t low = vdupq_n_f64(min_value);
    const float64x2_t high = vdupq_n_f64(max_value);
    std::size_t i = 0;
    for (; i + 2 <= count; i += 2) {
        float64x2_t values = vld1q_f64(a + i);
        if (has_min) {
            const uint64x2_t mask = vcltq_f64(values, low);
            values = vbslq_f64(mask, low, values);
        }
        if (has_max) {
            const uint64x2_t mask = vcgtq_f64(values, high);
            values = vbslq_f64(mask, high, values);
        }
        vst1q_f64(out + i, values);
    }
    for (; i < count; ++i) {
        double value = a[i];
        if (has_min && value < min_value)
            value = min_value;
        if (has_max && value > max_value)
            value = max_value;
        out[i] = value;
    }
}

/* Transcendental helpers mirroring the AVX2 kernels. */
float32x4_t expm1_f32x4(float32x4_t y) {
    const float32x4_t kf = vrndnq_f32(
        vmulq_f32(y, vdupq_n_f32(1.44269504088896341f)));
    float32x4_t r = vsubq_f32(y, vmulq_f32(kf, vdupq_n_f32(0.693145751953125f)));
    r = vsubq_f32(r, vmulq_f32(kf, vdupq_n_f32(1.428606765330187e-6f)));
    float32x4_t q = vdupq_n_f32(1.0f / 720.0f);
    q = vaddq_f32(vmulq_f32(q, r), vdupq_n_f32(1.0f / 120.0f));
    q = vaddq_f32(vmulq_f32(q, r), vdupq_n_f32(1.0f / 24.0f));
    q = vaddq_f32(vmulq_f32(q, r), vdupq_n_f32(1.0f / 6.0f));
    q = vaddq_f32(vmulq_f32(q, r), vdupq_n_f32(0.5f));
    q = vaddq_f32(vmulq_f32(q, r), vdupq_n_f32(1.0f));
    const int32x4_t ki = vcvtq_s32_f32(kf);
    const float32x4_t scale = vreinterpretq_f32_s32(vshlq_n_s32(
        vaddq_s32(ki, vdupq_n_s32(127)), 23));
    const float32x4_t full = vmulq_f32(
        vaddq_f32(vmulq_f32(r, q), vdupq_n_f32(1.0f)), scale);
    return vbslq_f32(vceqq_f32(kf, vdupq_n_f32(0.0f)),
                     vmulq_f32(r, q),
                     vsubq_f32(full, vdupq_n_f32(1.0f)));
}

float64x2_t expm1_f64x2(float64x2_t y) {
    const float64x2_t kf = vrndnq_f64(
        vmulq_f64(y, vdupq_n_f64(1.4426950408889634074)));
    float64x2_t r = vsubq_f64(
        y, vmulq_f64(kf, vdupq_n_f64(6.93147180369123816490e-01)));
    r = vsubq_f64(r, vmulq_f64(kf, vdupq_n_f64(1.90821492927058770002e-10)));
    float64x2_t q = vdupq_n_f64(1.0 / 479001600.0);
    q = vaddq_f64(vmulq_f64(q, r), vdupq_n_f64(1.0 / 39916800.0));
    q = vaddq_f64(vmulq_f64(q, r), vdupq_n_f64(1.0 / 3628800.0));
    q = vaddq_f64(vmulq_f64(q, r), vdupq_n_f64(1.0 / 362880.0));
    q = vaddq_f64(vmulq_f64(q, r), vdupq_n_f64(1.0 / 40320.0));
    q = vaddq_f64(vmulq_f64(q, r), vdupq_n_f64(1.0 / 5040.0));
    q = vaddq_f64(vmulq_f64(q, r), vdupq_n_f64(1.0 / 720.0));
    q = vaddq_f64(vmulq_f64(q, r), vdupq_n_f64(1.0 / 120.0));
    q = vaddq_f64(vmulq_f64(q, r), vdupq_n_f64(1.0 / 24.0));
    q = vaddq_f64(vmulq_f64(q, r), vdupq_n_f64(1.0 / 6.0));
    q = vaddq_f64(vmulq_f64(q, r), vdupq_n_f64(0.5));
    q = vaddq_f64(vmulq_f64(q, r), vdupq_n_f64(1.0));
    const int64x2_t ki = vcvtq_s64_f64(kf);
    const float64x2_t scale = vreinterpretq_f64_s64(vshlq_n_s64(
        vaddq_s64(ki, vdupq_n_s64(1023)), 52));
    const float64x2_t full = vmulq_f64(
        vaddq_f64(vmulq_f64(r, q), vdupq_n_f64(1.0)), scale);
    return vbslq_f64(vceqq_f64(kf, vdupq_n_f64(0.0)),
                     vmulq_f64(r, q),
                     vsubq_f64(full, vdupq_n_f64(1.0)));
}

float32x4_t exp_f32x4(float32x4_t x) {
    const float32x4_t kf = vrndnq_f32(
        vmulq_f32(x, vdupq_n_f32(1.44269504088896341f)));
    float32x4_t r = vsubq_f32(x, vmulq_f32(kf, vdupq_n_f32(0.693145751953125f)));
    r = vsubq_f32(r, vmulq_f32(kf, vdupq_n_f32(1.428606765330187e-6f)));
    float32x4_t p = vdupq_n_f32(1.0f / 720.0f);
    p = vaddq_f32(vmulq_f32(p, r), vdupq_n_f32(1.0f / 120.0f));
    p = vaddq_f32(vmulq_f32(p, r), vdupq_n_f32(1.0f / 24.0f));
    p = vaddq_f32(vmulq_f32(p, r), vdupq_n_f32(1.0f / 6.0f));
    p = vaddq_f32(vmulq_f32(p, r), vdupq_n_f32(0.5f));
    p = vaddq_f32(vmulq_f32(p, r), vdupq_n_f32(1.0f));
    p = vaddq_f32(vmulq_f32(p, r), vdupq_n_f32(1.0f));
    const int32x4_t ki = vcvtq_s32_f32(kf);
    const float32x4_t scale = vreinterpretq_f32_s32(vshlq_n_s32(
        vaddq_s32(ki, vdupq_n_s32(127)), 23));
    float32x4_t result = vmulq_f32(p, scale);
    result = vbslq_f32(vcgtq_f32(x, vdupq_n_f32(88.7228394f)),
                       vdupq_n_f32(std::numeric_limits<float>::infinity()),
                       result);
    result = vbslq_f32(vcltq_f32(x, vdupq_n_f32(-103.972084f)),
                       vdupq_n_f32(0.0f), result);
    return result;
}

float64x2_t exp_f64x2(float64x2_t x) {
    const float64x2_t kf = vrndnq_f64(
        vmulq_f64(x, vdupq_n_f64(1.4426950408889634074)));
    float64x2_t r = vsubq_f64(
        x, vmulq_f64(kf, vdupq_n_f64(6.93147180369123816490e-01)));
    r = vsubq_f64(r, vmulq_f64(kf, vdupq_n_f64(1.90821492927058770002e-10)));
    float64x2_t p = vdupq_n_f64(1.0 / 479001600.0);
    p = vaddq_f64(vmulq_f64(p, r), vdupq_n_f64(1.0 / 39916800.0));
    p = vaddq_f64(vmulq_f64(p, r), vdupq_n_f64(1.0 / 3628800.0));
    p = vaddq_f64(vmulq_f64(p, r), vdupq_n_f64(1.0 / 362880.0));
    p = vaddq_f64(vmulq_f64(p, r), vdupq_n_f64(1.0 / 40320.0));
    p = vaddq_f64(vmulq_f64(p, r), vdupq_n_f64(1.0 / 5040.0));
    p = vaddq_f64(vmulq_f64(p, r), vdupq_n_f64(1.0 / 720.0));
    p = vaddq_f64(vmulq_f64(p, r), vdupq_n_f64(1.0 / 120.0));
    p = vaddq_f64(vmulq_f64(p, r), vdupq_n_f64(1.0 / 24.0));
    p = vaddq_f64(vmulq_f64(p, r), vdupq_n_f64(1.0 / 6.0));
    p = vaddq_f64(vmulq_f64(p, r), vdupq_n_f64(0.5));
    p = vaddq_f64(vmulq_f64(p, r), vdupq_n_f64(1.0));
    p = vaddq_f64(vmulq_f64(p, r), vdupq_n_f64(1.0));
    const int64x2_t ki = vcvtq_s64_f64(kf);
    const float64x2_t scale = vreinterpretq_f64_s64(vshlq_n_s64(
        vaddq_s64(ki, vdupq_n_s64(1023)), 52));
    float64x2_t result = vmulq_f64(p, scale);
    result = vbslq_f64(vcgtq_f64(x, vdupq_n_f64(709.782712893384)),
                       vdupq_n_f64(std::numeric_limits<double>::infinity()),
                       result);
    result = vbslq_f64(vcltq_f64(x, vdupq_n_f64(-745.1332191019411)),
                       vdupq_n_f64(0.0), result);
    return result;
}

float32x4_t log_f32x4(float32x4_t x) {
    const int32x4_t bits = vreinterpretq_s32_f32(x);
    float32x4_t e = vcvtq_f32_s32(
        vsubq_s32(vshrq_n_s32(bits, 23), vdupq_n_s32(127)));
    float32x4_t m = vreinterpretq_f32_s32(vorrq_s32(
        vandq_s32(bits, vdupq_n_s32(0x007FFFFF)),
        vdupq_n_s32(127 << 23)));
    const uint32x4_t too_big = vcgtq_f32(m, vdupq_n_f32(1.4142135f));
    m = vbslq_f32(too_big, vmulq_f32(m, vdupq_n_f32(0.5f)), m);
    e = vaddq_f32(e, vbslq_f32(too_big, vdupq_n_f32(1.0f), vdupq_n_f32(0.0f)));
    const float32x4_t s = vdivq_f32(vsubq_f32(m, vdupq_n_f32(1.0f)),
                                   vaddq_f32(m, vdupq_n_f32(1.0f)));
    const float32x4_t s2 = vmulq_f32(s, s);
    float32x4_t p = vdupq_n_f32(1.0f / 9.0f);
    p = vaddq_f32(vmulq_f32(p, s2), vdupq_n_f32(1.0f / 7.0f));
    p = vaddq_f32(vmulq_f32(p, s2), vdupq_n_f32(1.0f / 5.0f));
    p = vaddq_f32(vmulq_f32(p, s2), vdupq_n_f32(1.0f / 3.0f));
    p = vaddq_f32(vmulq_f32(p, s2), vdupq_n_f32(1.0f));
    float32x4_t result = vaddq_f32(
        vmulq_f32(e, vdupq_n_f32(0.6931471805599453f)),
        vmulq_f32(vmulq_f32(s, p), vdupq_n_f32(2.0f)));
    result = vbslq_f32(vceqq_f32(x, vdupq_n_f32(0.0f)),
                       vdupq_n_f32(-std::numeric_limits<float>::infinity()),
                       result);
    result = vbslq_f32(vcltq_f32(x, vdupq_n_f32(0.0f)),
                       vdupq_n_f32(std::numeric_limits<float>::quiet_NaN()),
                       result);
    return result;
}

float64x2_t log_f64x2(float64x2_t x) {
    const int64x2_t bits = vreinterpretq_s64_f64(x);
    const int64x2_t exponent =
        vsubq_s64(vshrq_n_s64(bits, 52), vdupq_n_s64(1023));
    const float64x2_t e = vcvtq_f64_s64(exponent);
    float64x2_t m = vreinterpretq_f64_s64(vorrq_s64(
        vandq_s64(bits, vdupq_n_s64(0x000FFFFFFFFFFFFFll)),
        vdupq_n_s64(1023ll << 52)));
    const uint64x2_t too_big =
        vcgtq_f64(m, vdupq_n_f64(1.4142135623730951));
    m = vbslq_f64(too_big, vmulq_f64(m, vdupq_n_f64(0.5)), m);
    const float64x2_t e_adj = vaddq_f64(
        e, vbslq_f64(too_big, vdupq_n_f64(1.0), vdupq_n_f64(0.0)));
    const float64x2_t s = vdivq_f64(vsubq_f64(m, vdupq_n_f64(1.0)),
                                   vaddq_f64(m, vdupq_n_f64(1.0)));
    const float64x2_t s2 = vmulq_f64(s, s);
    float64x2_t p = vdupq_n_f64(1.0 / 17.0);
    p = vaddq_f64(vmulq_f64(p, s2), vdupq_n_f64(1.0 / 15.0));
    p = vaddq_f64(vmulq_f64(p, s2), vdupq_n_f64(1.0 / 13.0));
    p = vaddq_f64(vmulq_f64(p, s2), vdupq_n_f64(1.0 / 11.0));
    p = vaddq_f64(vmulq_f64(p, s2), vdupq_n_f64(1.0 / 9.0));
    p = vaddq_f64(vmulq_f64(p, s2), vdupq_n_f64(1.0 / 7.0));
    p = vaddq_f64(vmulq_f64(p, s2), vdupq_n_f64(1.0 / 5.0));
    p = vaddq_f64(vmulq_f64(p, s2), vdupq_n_f64(1.0 / 3.0));
    p = vaddq_f64(vmulq_f64(p, s2), vdupq_n_f64(1.0));
    float64x2_t result = vaddq_f64(
        vmulq_f64(e_adj, vdupq_n_f64(0.6931471805599453)),
        vmulq_f64(vmulq_f64(s, p), vdupq_n_f64(2.0)));
    result = vbslq_f64(vceqq_f64(x, vdupq_n_f64(0.0)),
                       vdupq_n_f64(-std::numeric_limits<double>::infinity()),
                       result);
    result = vbslq_f64(vcltq_f64(x, vdupq_n_f64(0.0)),
                       vdupq_n_f64(std::numeric_limits<double>::quiet_NaN()),
                       result);
    return result;
}

float32x4_t tanh_f32x4(float32x4_t x) {
    const float32x4_t sign = vreinterpretq_f32_u32(
        vandq_u32(vreinterpretq_u32_f32(x), vdupq_n_u32(0x80000000u)));
    float32x4_t ax = vminq_f32(vabsq_f32(x), vdupq_n_f32(9.0f));
    const float32x4_t em1 = expm1_f32x4(vaddq_f32(ax, ax));
    const float32x4_t result = vdivq_f32(
        em1, vaddq_f32(em1, vdupq_n_f32(2.0f)));
    return vreinterpretq_f32_u32(vorrq_u32(vreinterpretq_u32_f32(result),
                                           vreinterpretq_u32_f32(sign)));
}

float64x2_t tanh_f64x2(float64x2_t x) {
    const float64x2_t sign = vreinterpretq_f64_u64(
        vandq_u64(vreinterpretq_u64_f64(x), vdupq_n_u64(0x8000000000000000ull)));
    float64x2_t ax = vminq_f64(vabsq_f64(x), vdupq_n_f64(20.0));
    const float64x2_t em1 = expm1_f64x2(vaddq_f64(ax, ax));
    const float64x2_t result = vdivq_f64(
        em1, vaddq_f64(em1, vdupq_n_f64(2.0)));
    return vreinterpretq_f64_u64(vorrq_u64(vreinterpretq_u64_f64(result),
                                           vreinterpretq_u64_f64(sign)));
}

void sincos_f32x4(float32x4_t x, float32x4_t *sin_out, float32x4_t *cos_out) {
    const float32x4_t q = vrndnq_f32(
        vmulq_f32(x, vdupq_n_f32(0.6366197723675814f)));
    float32x4_t r = vsubq_f32(x, vmulq_f32(q, vdupq_n_f32(1.57079625129699707031f)));
    r = vsubq_f32(r, vmulq_f32(q, vdupq_n_f32(7.54978941586159635335e-8f)));
    const float32x4_t r2 = vmulq_f32(r, r);
    float32x4_t sp = vdupq_n_f32(-1.0f / 39916800.0f);
    sp = vaddq_f32(vmulq_f32(sp, r2), vdupq_n_f32(1.0f / 362880.0f));
    sp = vaddq_f32(vmulq_f32(sp, r2), vdupq_n_f32(-1.0f / 5040.0f));
    sp = vaddq_f32(vmulq_f32(sp, r2), vdupq_n_f32(1.0f / 120.0f));
    sp = vaddq_f32(vmulq_f32(sp, r2), vdupq_n_f32(-1.0f / 6.0f));
    sp = vaddq_f32(vmulq_f32(sp, r2), vdupq_n_f32(1.0f));
    const float32x4_t sin_r = vmulq_f32(r, sp);
    float32x4_t cp = vdupq_n_f32(-1.0f / 3628800.0f);
    cp = vaddq_f32(vmulq_f32(cp, r2), vdupq_n_f32(1.0f / 40320.0f));
    cp = vaddq_f32(vmulq_f32(cp, r2), vdupq_n_f32(-1.0f / 720.0f));
    cp = vaddq_f32(vmulq_f32(cp, r2), vdupq_n_f32(1.0f / 24.0f));
    cp = vaddq_f32(vmulq_f32(cp, r2), vdupq_n_f32(-0.5f));
    cp = vaddq_f32(vmulq_f32(cp, r2), vdupq_n_f32(1.0f));
    const float32x4_t cos_r = cp;
    const int32x4_t quadrant =
        vandq_s32(vcvtq_s32_f32(q), vdupq_n_s32(3));
    const uint32x4_t is1 = vceqq_s32(quadrant, vdupq_n_s32(1));
    const uint32x4_t is2 = vceqq_s32(quadrant, vdupq_n_s32(2));
    const uint32x4_t is3 = vceqq_s32(quadrant, vdupq_n_s32(3));
    float32x4_t sin_result = vbslq_f32(is1, cos_r, sin_r);
    sin_result = vbslq_f32(is2, vnegq_f32(sin_r), sin_result);
    sin_result = vbslq_f32(is3, vnegq_f32(cos_r), sin_result);
    float32x4_t cos_result = vbslq_f32(is1, vnegq_f32(sin_r), cos_r);
    cos_result = vbslq_f32(is2, vnegq_f32(cos_r), cos_result);
    cos_result = vbslq_f32(is3, sin_r, cos_result);
    *sin_out = sin_result;
    *cos_out = cos_result;
}

void sincos_f64x2(float64x2_t x, float64x2_t *sin_out, float64x2_t *cos_out) {
    const float64x2_t q = vrndnq_f64(
        vmulq_f64(x, vdupq_n_f64(0.63661977236758134308)));
    float64x2_t r = vsubq_f64(
        x, vmulq_f64(q, vdupq_n_f64(1.57079632673412561417)));
    r = vsubq_f64(r, vmulq_f64(q, vdupq_n_f64(6.07710050650619224932e-11)));
    const float64x2_t r2 = vmulq_f64(r, r);
    float64x2_t sp = vdupq_n_f64(1.0 / 355687428096000.0);
    sp = vaddq_f64(vmulq_f64(sp, r2), vdupq_n_f64(-1.0 / 1307674368000.0));
    sp = vaddq_f64(vmulq_f64(sp, r2), vdupq_n_f64(1.0 / 6227020800.0));
    sp = vaddq_f64(vmulq_f64(sp, r2), vdupq_n_f64(-1.0 / 39916800.0));
    sp = vaddq_f64(vmulq_f64(sp, r2), vdupq_n_f64(1.0 / 362880.0));
    sp = vaddq_f64(vmulq_f64(sp, r2), vdupq_n_f64(-1.0 / 5040.0));
    sp = vaddq_f64(vmulq_f64(sp, r2), vdupq_n_f64(1.0 / 120.0));
    sp = vaddq_f64(vmulq_f64(sp, r2), vdupq_n_f64(-1.0 / 6.0));
    sp = vaddq_f64(vmulq_f64(sp, r2), vdupq_n_f64(1.0));
    const float64x2_t sin_r = vmulq_f64(r, sp);
    float64x2_t cp = vdupq_n_f64(-1.0 / 6402373705728000.0);
    cp = vaddq_f64(vmulq_f64(cp, r2), vdupq_n_f64(1.0 / 20922789888000.0));
    cp = vaddq_f64(vmulq_f64(cp, r2), vdupq_n_f64(-1.0 / 87178291200.0));
    cp = vaddq_f64(vmulq_f64(cp, r2), vdupq_n_f64(1.0 / 479001600.0));
    cp = vaddq_f64(vmulq_f64(cp, r2), vdupq_n_f64(-1.0 / 3628800.0));
    cp = vaddq_f64(vmulq_f64(cp, r2), vdupq_n_f64(1.0 / 40320.0));
    cp = vaddq_f64(vmulq_f64(cp, r2), vdupq_n_f64(-1.0 / 720.0));
    cp = vaddq_f64(vmulq_f64(cp, r2), vdupq_n_f64(1.0 / 24.0));
    cp = vaddq_f64(vmulq_f64(cp, r2), vdupq_n_f64(-0.5));
    cp = vaddq_f64(vmulq_f64(cp, r2), vdupq_n_f64(1.0));
    const float64x2_t cos_r = cp;
    const int64x2_t quadrant =
        vandq_s64(vcvtq_s64_f64(q), vdupq_n_s64(3));
    const uint64x2_t is1 = vceqq_s64(quadrant, vdupq_n_s64(1));
    const uint64x2_t is2 = vceqq_s64(quadrant, vdupq_n_s64(2));
    const uint64x2_t is3 = vceqq_s64(quadrant, vdupq_n_s64(3));
    float64x2_t sin_result = vbslq_f64(is1, cos_r, sin_r);
    sin_result = vbslq_f64(is2, vnegq_f64(sin_r), sin_result);
    sin_result = vbslq_f64(is3, vnegq_f64(cos_r), sin_result);
    float64x2_t cos_result = vbslq_f64(is1, vnegq_f64(sin_r), cos_r);
    cos_result = vbslq_f64(is2, vnegq_f64(cos_r), cos_result);
    cos_result = vbslq_f64(is3, sin_r, cos_result);
    *sin_out = sin_result;
    *cos_out = cos_result;
}

void exp_f32(const float *a, float *out, std::size_t count) {
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4)
        vst1q_f32(out + i, exp_f32x4(vld1q_f32(a + i)));
    for (; i < count; ++i)
        out[i] = std::exp(a[i]);
}

void log_f32(const float *a, float *out, std::size_t count) {
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4)
        vst1q_f32(out + i, log_f32x4(vld1q_f32(a + i)));
    for (; i < count; ++i)
        out[i] = std::log(a[i]);
}

void exp_f64(const double *a, double *out, std::size_t count) {
    std::size_t i = 0;
    for (; i + 2 <= count; i += 2)
        vst1q_f64(out + i, exp_f64x2(vld1q_f64(a + i)));
    for (; i < count; ++i)
        out[i] = std::exp(a[i]);
}

void log_f64(const double *a, double *out, std::size_t count) {
    std::size_t i = 0;
    for (; i + 2 <= count; i += 2)
        vst1q_f64(out + i, log_f64x2(vld1q_f64(a + i)));
    for (; i < count; ++i)
        out[i] = std::log(a[i]);
}

/* T2 elementwise math kernels. */
float32x4_t math_round_away_f32x4(float32x4_t x) {
    return vbslq_f32(vceqq_f32(x, x), vrndaq_f32(x), x);
}

float64x2_t math_round_away_f64x2(float64x2_t x) {
    return vbslq_f64(vceqq_f64(x, x), vrndaq_f64(x), x);
}

float32x4_t math_sign_f32x4(float32x4_t x) {
    const float32x4_t zero = vdupq_n_f32(0.0f);
    float32x4_t result =
        vbslq_f32(vcgtq_f32(x, zero), vdupq_n_f32(1.0f), vdupq_n_f32(0.0f));
    result = vbslq_f32(vcltq_f32(x, zero), vdupq_n_f32(-1.0f), result);
    return vbslq_f32(vmvnq_u32(vceqq_f32(x, x)), x, result);
}

float64x2_t math_sign_f64x2(float64x2_t x) {
    const float64x2_t zero = vdupq_n_f64(0.0);
    float64x2_t result =
        vbslq_f64(vcgtq_f64(x, zero), vdupq_n_f64(1.0), vdupq_n_f64(0.0));
    result = vbslq_f64(vcltq_f64(x, zero), vdupq_n_f64(-1.0), result);
    return vbslq_f64(vmvnq_u64(vceqq_f64(x, x)), x, result);
}

float64x2_t math_log2_f64x2(float64x2_t x) {
    const float64x2_t one = vdupq_n_f64(1.0);
    const int64x2_t bits = vreinterpretq_s64_f64(x);
    const int64x2_t exponent =
        vsubq_s64(vshrq_n_s64(bits, 52), vdupq_n_s64(1023));
    float64x2_t e = vcvtq_f64_s64(exponent);
    const uint64x2_t mantissa =
        vandq_u64(vreinterpretq_u64_s64(bits),
                  vdupq_n_u64(0x000FFFFFFFFFFFFFull));
    float64x2_t m = vreinterpretq_f64_u64(vorrq_u64(
        mantissa, vdupq_n_u64(1023ull << 52)));
    const uint64x2_t too_big =
        vcgtq_f64(m, vdupq_n_f64(1.4142135623730951));
    m = vbslq_f64(too_big, vmulq_f64(m, vdupq_n_f64(0.5)), m);
    e = vaddq_f64(e, vbslq_f64(too_big, vdupq_n_f64(1.0),
                               vdupq_n_f64(0.0)));
    const float64x2_t s = vdivq_f64(vsubq_f64(m, one), vaddq_f64(m, one));
    const float64x2_t s2 = vmulq_f64(s, s);
    float64x2_t p = vdupq_n_f64(1.0 / 17.0);
    p = vaddq_f64(vmulq_f64(p, s2), vdupq_n_f64(1.0 / 15.0));
    p = vaddq_f64(vmulq_f64(p, s2), vdupq_n_f64(1.0 / 13.0));
    p = vaddq_f64(vmulq_f64(p, s2), vdupq_n_f64(1.0 / 11.0));
    p = vaddq_f64(vmulq_f64(p, s2), vdupq_n_f64(1.0 / 9.0));
    p = vaddq_f64(vmulq_f64(p, s2), vdupq_n_f64(1.0 / 7.0));
    p = vaddq_f64(vmulq_f64(p, s2), vdupq_n_f64(1.0 / 5.0));
    p = vaddq_f64(vmulq_f64(p, s2), vdupq_n_f64(1.0 / 3.0));
    p = vaddq_f64(vmulq_f64(p, s2), one);
    const float64x2_t ln_m =
        vmulq_f64(vmulq_f64(s, p), vdupq_n_f64(2.0));
    float64x2_t result = vaddq_f64(
        e, vmulq_f64(ln_m, vdupq_n_f64(1.4426950408889634)));
    result = vbslq_f64(
        vceqq_f64(x, vdupq_n_f64(0.0)),
        vdupq_n_f64(-std::numeric_limits<double>::infinity()), result);
    result = vbslq_f64(
        vcltq_f64(x, vdupq_n_f64(0.0)),
        vdupq_n_f64(std::numeric_limits<double>::quiet_NaN()), result);
    result = vbslq_f64(
        vceqq_f64(x, vdupq_n_f64(std::numeric_limits<double>::infinity())),
        vdupq_n_f64(std::numeric_limits<double>::infinity()), result);
    return vbslq_f64(vmvnq_u64(vceqq_f64(x, x)), x, result);
}

float64x2_t math_log10_f64x2(float64x2_t x) {
    float64x2_t result =
        vmulq_f64(log_f64x2(x), vdupq_n_f64(0.43429448190325182765));
    result = vbslq_f64(
        vceqq_f64(x, vdupq_n_f64(std::numeric_limits<double>::infinity())),
        vdupq_n_f64(std::numeric_limits<double>::infinity()), result);
    return vbslq_f64(vmvnq_u64(vceqq_f64(x, x)), x, result);
}

float64x2_t math_exp2_f64x2(float64x2_t x) {
    float64x2_t kf = vrndnq_f64(x);
    kf = vminq_f64(kf, vdupq_n_f64(1023.0));
    const float64x2_t f = vsubq_f64(x, kf);
    const float64x2_t p = exp_f64x2(
        vmulq_f64(f, vdupq_n_f64(0.6931471805599453)));
    const int64x2_t ki = vcvtq_s64_f64(kf);
    const float64x2_t scale = vreinterpretq_f64_s64(vshlq_n_s64(
        vaddq_s64(ki, vdupq_n_s64(1023)), 52));
    float64x2_t result = vmulq_f64(p, scale);
    result = vbslq_f64(vcgeq_f64(x, vdupq_n_f64(1024.0)),
                       vdupq_n_f64(std::numeric_limits<double>::infinity()),
                       result);
    result = vbslq_f64(vcleq_f64(x, vdupq_n_f64(-1075.0)),
                       vdupq_n_f64(0.0), result);
    return vbslq_f64(vmvnq_u64(vceqq_f64(x, x)), x, result);
}

float32x4_t math_log2_f32x4(float32x4_t x) {
    return vcombine_f32(
        vcvt_f32_f64(math_log2_f64x2(vcvt_f64_f32(vget_low_f32(x)))),
        vcvt_f32_f64(math_log2_f64x2(vcvt_f64_f32(vget_high_f32(x)))));
}

float32x4_t math_log10_f32x4(float32x4_t x) {
    return vcombine_f32(
        vcvt_f32_f64(math_log10_f64x2(vcvt_f64_f32(vget_low_f32(x)))),
        vcvt_f32_f64(math_log10_f64x2(vcvt_f64_f32(vget_high_f32(x)))));
}

float32x4_t math_exp2_f32x4(float32x4_t x) {
    return vcombine_f32(
        vcvt_f32_f64(math_exp2_f64x2(vcvt_f64_f32(vget_low_f32(x)))),
        vcvt_f32_f64(math_exp2_f64x2(vcvt_f64_f32(vget_high_f32(x)))));
}

float32x4_t math_minimum_f32x4(float32x4_t a, float32x4_t b) {
    const uint32x4_t mask = vcltq_f32(b, a);
    const float32x4_t result = vbslq_f32(mask, b, a);
    const uint32x4_t nan = vorrq_u32(vmvnq_u32(vceqq_f32(a, a)),
                                     vmvnq_u32(vceqq_f32(b, b)));
    return vbslq_f32(
        nan, vdupq_n_f32(std::numeric_limits<float>::quiet_NaN()), result);
}

float32x4_t math_maximum_f32x4(float32x4_t a, float32x4_t b) {
    const uint32x4_t mask = vcgtq_f32(b, a);
    const float32x4_t result = vbslq_f32(mask, b, a);
    const uint32x4_t nan = vorrq_u32(vmvnq_u32(vceqq_f32(a, a)),
                                     vmvnq_u32(vceqq_f32(b, b)));
    return vbslq_f32(
        nan, vdupq_n_f32(std::numeric_limits<float>::quiet_NaN()), result);
}

float64x2_t math_minimum_f64x2(float64x2_t a, float64x2_t b) {
    const uint64x2_t mask = vcltq_f64(b, a);
    const float64x2_t result = vbslq_f64(mask, b, a);
    const uint64x2_t nan = vorrq_u64(vmvnq_u64(vceqq_f64(a, a)),
                                     vmvnq_u64(vceqq_f64(b, b)));
    return vbslq_f64(
        nan, vdupq_n_f64(std::numeric_limits<double>::quiet_NaN()), result);
}

float64x2_t math_maximum_f64x2(float64x2_t a, float64x2_t b) {
    const uint64x2_t mask = vcgtq_f64(b, a);
    const float64x2_t result = vbslq_f64(mask, b, a);
    const uint64x2_t nan = vorrq_u64(vmvnq_u64(vceqq_f64(a, a)),
                                     vmvnq_u64(vceqq_f64(b, b)));
    return vbslq_f64(
        nan, vdupq_n_f64(std::numeric_limits<double>::quiet_NaN()), result);
}

void math_unary_f32(const float *a, float *out, std::size_t count, int op) {
    const float32x4_t one = vdupq_n_f32(1.0f);
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        const float32x4_t x = vld1q_f32(a + i);
        float32x4_t y = x;
        switch (static_cast<tensor_math_unary_op>(op)) {
            case TENSOR_MATH_FLOOR: y = vrndmq_f32(x); break;
            case TENSOR_MATH_CEIL: y = vrndpq_f32(x); break;
            case TENSOR_MATH_ROUND: y = math_round_away_f32x4(x); break;
            case TENSOR_MATH_TRUNC: y = vrndq_f32(x); break;
            case TENSOR_MATH_SIGN: y = math_sign_f32x4(x); break;
            case TENSOR_MATH_RECIPROCAL: y = vdivq_f32(one, x); break;
            case TENSOR_MATH_RSQRT:
                y = vdivq_f32(one, vsqrtq_f32(x));
                break;
            case TENSOR_MATH_EXP2: y = math_exp2_f32x4(x); break;
            case TENSOR_MATH_LOG2: y = math_log2_f32x4(x); break;
            case TENSOR_MATH_LOG10: y = math_log10_f32x4(x); break;
        }
        vst1q_f32(out + i, y);
    }
    math_unary_scalar(a + i, out + i, count - i, op);
}

void math_unary_f64(const double *a, double *out, std::size_t count, int op) {
    const float64x2_t one = vdupq_n_f64(1.0);
    const float64x2_t min_normal =
        vdupq_n_f64(std::numeric_limits<double>::min());
    std::size_t i = 0;
    for (; i + 2 <= count; i += 2) {
        const float64x2_t x = vld1q_f64(a + i);
        float64x2_t y = x;
        switch (static_cast<tensor_math_unary_op>(op)) {
            case TENSOR_MATH_FLOOR: y = vrndmq_f64(x); break;
            case TENSOR_MATH_CEIL: y = vrndpq_f64(x); break;
            case TENSOR_MATH_ROUND: y = math_round_away_f64x2(x); break;
            case TENSOR_MATH_TRUNC: y = vrndq_f64(x); break;
            case TENSOR_MATH_SIGN: y = math_sign_f64x2(x); break;
            case TENSOR_MATH_RECIPROCAL: y = vdivq_f64(one, x); break;
            case TENSOR_MATH_RSQRT:
                y = vdivq_f64(one, vsqrtq_f64(x));
                break;
            case TENSOR_MATH_EXP2: {
                y = math_exp2_f64x2(x);
                const uint64x2_t small =
                    vcltq_f64(x, vdupq_n_f64(-1022.5));
                double lanes[2];
                vst1q_f64(lanes, x);
                if (vgetq_lane_u64(small, 0) != 0)
                    y = vsetq_lane_f64(std::exp2(lanes[0]), y, 0);
                if (vgetq_lane_u64(small, 1) != 0)
                    y = vsetq_lane_f64(std::exp2(lanes[1]), y, 1);
                break;
            }
            case TENSOR_MATH_LOG2:
            case TENSOR_MATH_LOG10: {
                y = op == TENSOR_MATH_LOG2 ? math_log2_f64x2(x)
                                           : math_log10_f64x2(x);
                const uint64x2_t tiny = vandq_u64(
                    vcgtq_f64(x, vdupq_n_f64(0.0)),
                    vcltq_f64(x, min_normal));
                double lanes[2];
                vst1q_f64(lanes, x);
                if (vgetq_lane_u64(tiny, 0) != 0)
                    y = vsetq_lane_f64(op == TENSOR_MATH_LOG2
                                           ? std::log2(lanes[0])
                                           : std::log10(lanes[0]),
                                       y, 0);
                if (vgetq_lane_u64(tiny, 1) != 0)
                    y = vsetq_lane_f64(op == TENSOR_MATH_LOG2
                                           ? std::log2(lanes[1])
                                           : std::log10(lanes[1]),
                                       y, 1);
                break;
            }
        }
        vst1q_f64(out + i, y);
    }
    math_unary_scalar(a + i, out + i, count - i, op);
}

void math_binary_f32(const float *a, const float *b, float *out,
                     std::size_t count, int op) {
    if (op != TENSOR_MATH_MINIMUM && op != TENSOR_MATH_MAXIMUM) {
        math_binary_scalar(a, b, out, count, op);
        return;
    }
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        const float32x4_t left = vld1q_f32(a + i);
        const float32x4_t right = vld1q_f32(b + i);
        const float32x4_t result =
            op == TENSOR_MATH_MINIMUM ? math_minimum_f32x4(left, right)
                                      : math_maximum_f32x4(left, right);
        vst1q_f32(out + i, result);
    }
    math_binary_scalar(a + i, b + i, out + i, count - i, op);
}

void math_binary_f64(const double *a, const double *b, double *out,
                     std::size_t count, int op) {
    if (op != TENSOR_MATH_MINIMUM && op != TENSOR_MATH_MAXIMUM) {
        math_binary_scalar(a, b, out, count, op);
        return;
    }
    std::size_t i = 0;
    for (; i + 2 <= count; i += 2) {
        const float64x2_t left = vld1q_f64(a + i);
        const float64x2_t right = vld1q_f64(b + i);
        const float64x2_t result =
            op == TENSOR_MATH_MINIMUM ? math_minimum_f64x2(left, right)
                                      : math_maximum_f64x2(left, right);
        vst1q_f64(out + i, result);
    }
    math_binary_scalar(a + i, b + i, out + i, count - i, op);
}

/* T1 comparison/logical/classification kernels. */
void store_mask_f32x4(uint32x4_t mask, unsigned char *out) {
    const uint32x4_t bits = vandq_u32(mask, vdupq_n_u32(1));
    const std::uint32_t packed =
        vgetq_lane_u32(bits, 0) |
        (vgetq_lane_u32(bits, 1) << 8) |
        (vgetq_lane_u32(bits, 2) << 16) |
        (vgetq_lane_u32(bits, 3) << 24);
    std::memcpy(out, &packed, sizeof(packed));
}

void store_mask_f64x2(uint64x2_t mask, unsigned char *out) {
    const uint64x2_t bits = vandq_u64(mask, vdupq_n_u64(1));
    const std::uint32_t packed =
        static_cast<std::uint32_t>(vgetq_lane_u64(bits, 0)) |
        (static_cast<std::uint32_t>(vgetq_lane_u64(bits, 1)) << 8);
    std::memcpy(out, &packed, 2);
}

uint32x4_t compare_mask_f32x4(float32x4_t left, float32x4_t right, int op) {
    switch (static_cast<tensor_compare_op>(op)) {
        case TENSOR_CMP_EQ: return vceqq_f32(left, right);
        case TENSOR_CMP_NE: return vmvnq_u32(vceqq_f32(left, right));
        case TENSOR_CMP_LT: return vcltq_f32(left, right);
        case TENSOR_CMP_LE: return vcleq_f32(left, right);
        case TENSOR_CMP_GT: return vcgtq_f32(left, right);
        case TENSOR_CMP_GE: return vcgeq_f32(left, right);
    }
    return vdupq_n_u32(0);
}

uint64x2_t compare_mask_f64x2(float64x2_t left, float64x2_t right, int op) {
    switch (static_cast<tensor_compare_op>(op)) {
        case TENSOR_CMP_EQ: return vceqq_f64(left, right);
        case TENSOR_CMP_NE: return vmvnq_u64(vceqq_f64(left, right));
        case TENSOR_CMP_LT: return vcltq_f64(left, right);
        case TENSOR_CMP_LE: return vcleq_f64(left, right);
        case TENSOR_CMP_GT: return vcgtq_f64(left, right);
        case TENSOR_CMP_GE: return vcgeq_f64(left, right);
    }
    return vdupq_n_u64(0);
}

void compare_f32(const float *a, const float *b, unsigned char *out,
                 std::size_t count, int op) {
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        const float32x4_t left = vld1q_f32(a + i);
        const float32x4_t right = vld1q_f32(b + i);
        store_mask_f32x4(compare_mask_f32x4(left, right, op), out + i);
    }
    compare_scalar(a + i, b + i, out + i, count - i, op);
}

void compare_f64(const double *a, const double *b, unsigned char *out,
                 std::size_t count, int op) {
    std::size_t i = 0;
    for (; i + 2 <= count; i += 2) {
        const float64x2_t left = vld1q_f64(a + i);
        const float64x2_t right = vld1q_f64(b + i);
        store_mask_f64x2(compare_mask_f64x2(left, right, op), out + i);
    }
    compare_scalar(a + i, b + i, out + i, count - i, op);
}

void logical_binary_f32(const float *a, const float *b, unsigned char *out,
                        std::size_t count, int op) {
    const float32x4_t zero = vdupq_n_f32(0.0f);
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        const float32x4_t left = vld1q_f32(a + i);
        const float32x4_t right = vld1q_f32(b + i);
        const uint32x4_t left_nz =
            vmvnq_u32(vceqq_f32(left, zero));
        const uint32x4_t right_nz =
            vmvnq_u32(vceqq_f32(right, zero));
        const uint32x4_t mask =
            op == TENSOR_LOGICAL_AND ? vandq_u32(left_nz, right_nz)
                                     : vorrq_u32(left_nz, right_nz);
        store_mask_f32x4(mask, out + i);
    }
    logical_binary_scalar(a + i, b + i, out + i, count - i, op);
}

void logical_binary_f64(const double *a, const double *b, unsigned char *out,
                        std::size_t count, int op) {
    const float64x2_t zero = vdupq_n_f64(0.0);
    std::size_t i = 0;
    for (; i + 2 <= count; i += 2) {
        const float64x2_t left = vld1q_f64(a + i);
        const float64x2_t right = vld1q_f64(b + i);
        const uint64x2_t left_nz =
            vmvnq_u64(vceqq_f64(left, zero));
        const uint64x2_t right_nz =
            vmvnq_u64(vceqq_f64(right, zero));
        const uint64x2_t mask =
            op == TENSOR_LOGICAL_AND ? vandq_u64(left_nz, right_nz)
                                     : vorrq_u64(left_nz, right_nz);
        store_mask_f64x2(mask, out + i);
    }
    logical_binary_scalar(a + i, b + i, out + i, count - i, op);
}

void logical_binary_u8(const std::uint8_t *a, const std::uint8_t *b,
                       unsigned char *out, std::size_t count, int op) {
    const uint8x16_t zero = vdupq_n_u8(0);
    const uint8x16_t ones = vdupq_n_u8(1);
    std::size_t i = 0;
    for (; i + 16 <= count; i += 16) {
        const uint8x16_t left = vld1q_u8(a + i);
        const uint8x16_t right = vld1q_u8(b + i);
        const uint8x16_t left_nz = vmvnq_u8(vceqq_u8(left, zero));
        const uint8x16_t right_nz = vmvnq_u8(vceqq_u8(right, zero));
        const uint8x16_t mask =
            op == TENSOR_LOGICAL_AND ? vandq_u8(left_nz, right_nz)
                                     : vorrq_u8(left_nz, right_nz);
        vst1q_u8(reinterpret_cast<std::uint8_t *>(out + i),
                 vandq_u8(mask, ones));
    }
    logical_binary_scalar(a + i, b + i, out + i, count - i, op);
}

void logical_not_f32(const float *a, unsigned char *out, std::size_t count) {
    const float32x4_t zero = vdupq_n_f32(0.0f);
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        const float32x4_t x = vld1q_f32(a + i);
        store_mask_f32x4(vceqq_f32(x, zero), out + i);
    }
    logical_not_scalar(a + i, out + i, count - i);
}

void logical_not_f64(const double *a, unsigned char *out,
                     std::size_t count) {
    const float64x2_t zero = vdupq_n_f64(0.0);
    std::size_t i = 0;
    for (; i + 2 <= count; i += 2) {
        const float64x2_t x = vld1q_f64(a + i);
        store_mask_f64x2(vceqq_f64(x, zero), out + i);
    }
    logical_not_scalar(a + i, out + i, count - i);
}

void logical_not_u8(const std::uint8_t *a, unsigned char *out,
                    std::size_t count) {
    const uint8x16_t zero = vdupq_n_u8(0);
    const uint8x16_t ones = vdupq_n_u8(1);
    std::size_t i = 0;
    for (; i + 16 <= count; i += 16) {
        const uint8x16_t x = vld1q_u8(a + i);
        vst1q_u8(reinterpret_cast<std::uint8_t *>(out + i),
                 vandq_u8(vceqq_u8(x, zero), ones));
    }
    logical_not_scalar(a + i, out + i, count - i);
}

void fp_check_f32(const float *a, unsigned char *out, std::size_t count,
                  int op) {
    const float32x4_t inf =
        vdupq_n_f32(std::numeric_limits<float>::infinity());
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        const float32x4_t x = vld1q_f32(a + i);
        uint32x4_t mask = vdupq_n_u32(0);
        switch (static_cast<tensor_fp_check_op>(op)) {
            case TENSOR_FP_ISNAN:
                mask = vmvnq_u32(vceqq_f32(x, x));
                break;
            case TENSOR_FP_ISINF: {
                const float32x4_t abs_x = vabsq_f32(x);
                mask = vceqq_f32(abs_x, inf);
                break;
            }
            case TENSOR_FP_ISFINITE: {
                const float32x4_t abs_x = vabsq_f32(x);
                mask = vcltq_f32(abs_x, inf);
                break;
            }
        }
        store_mask_f32x4(mask, out + i);
    }
    fp_check_scalar(a + i, out + i, count - i, op);
}

void fp_check_f64(const double *a, unsigned char *out, std::size_t count,
                  int op) {
    const float64x2_t inf =
        vdupq_n_f64(std::numeric_limits<double>::infinity());
    std::size_t i = 0;
    for (; i + 2 <= count; i += 2) {
        const float64x2_t x = vld1q_f64(a + i);
        uint64x2_t mask = vdupq_n_u64(0);
        switch (static_cast<tensor_fp_check_op>(op)) {
            case TENSOR_FP_ISNAN:
                mask = vmvnq_u64(vceqq_f64(x, x));
                break;
            case TENSOR_FP_ISINF: {
                const float64x2_t abs_x = vabsq_f64(x);
                mask = vceqq_f64(abs_x, inf);
                break;
            }
            case TENSOR_FP_ISFINITE: {
                const float64x2_t abs_x = vabsq_f64(x);
                mask = vcltq_f64(abs_x, inf);
                break;
            }
        }
        store_mask_f64x2(mask, out + i);
    }
    fp_check_scalar(a + i, out + i, count - i, op);
}

/* T3 nonzero reductions: contiguous full reduction and per-lane axis counts. */
std::uint64_t count_nonzero_f32(const float *a, std::size_t count) {
    const float32x4_t zero = vdupq_n_f32(0.0f);
    const uint32x4_t ones = vdupq_n_u32(1);
    uint64x2_t low = vdupq_n_u64(0);
    uint64x2_t high = vdupq_n_u64(0);
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        const uint32x4_t mask =
            vmvnq_u32(vceqq_f32(vld1q_f32(a + i), zero));
        const uint32x4_t bits = vandq_u32(mask, ones);
        low = vaddq_u64(low, vmovl_u32(vget_low_u32(bits)));
        high = vaddq_u64(high, vmovl_u32(vget_high_u32(bits)));
    }
    std::uint64_t total = vgetq_lane_u64(low, 0) +
                          vgetq_lane_u64(low, 1) +
                          vgetq_lane_u64(high, 0) +
                          vgetq_lane_u64(high, 1);
    for (; i < count; ++i)
        if (a[i] != 0.0f)
            ++total;
    return total;
}

std::uint64_t count_nonzero_f64(const double *a, std::size_t count) {
    const float64x2_t zero = vdupq_n_f64(0.0);
    const uint64x2_t ones = vdupq_n_u64(1);
    uint64x2_t accumulator = vdupq_n_u64(0);
    std::size_t i = 0;
    for (; i + 2 <= count; i += 2) {
        const uint64x2_t mask =
            vmvnq_u64(vceqq_f64(vld1q_f64(a + i), zero));
        accumulator =
            vaddq_u64(accumulator, vandq_u64(mask, ones));
    }
    std::uint64_t total = vgetq_lane_u64(accumulator, 0) +
                          vgetq_lane_u64(accumulator, 1);
    for (; i < count; ++i)
        if (a[i] != 0.0)
            ++total;
    return total;
}

std::uint64_t count_nonzero_u8(const std::uint8_t *a,
                               std::size_t count) {
    const uint8x16_t zero = vdupq_n_u8(0);
    const uint8x16_t ones = vdupq_n_u8(1);
    uint32x4_t accumulator = vdupq_n_u32(0);
    std::size_t i = 0;
    for (; i + 16 <= count; i += 16) {
        const uint8x16_t nonzero = vandq_u8(
            vmvnq_u8(vceqq_u8(vld1q_u8(a + i), zero)), ones);
        accumulator = vaddq_u32(
            accumulator, vpaddlq_u16(vpaddlq_u8(nonzero)));
    }
    std::uint64_t total = vgetq_lane_u32(accumulator, 0) +
                          vgetq_lane_u32(accumulator, 1) +
                          vgetq_lane_u32(accumulator, 2) +
                          vgetq_lane_u32(accumulator, 3);
    for (; i < count; ++i)
        if (a[i] != 0)
            ++total;
    return total;
}

void count_nonzero_axis_f32(const float *a, std::uint64_t *counts,
                            std::size_t outer, std::size_t axis,
                            std::size_t inner) {
    const float32x4_t zero = vdupq_n_f32(0.0f);
    const uint32x4_t ones = vdupq_n_u32(1);
    for (std::size_t o = 0; o < outer; ++o) {
        const float *slice = a + o * axis * inner;
        std::uint64_t *out = counts + o * inner;
        std::size_t j = 0;
        for (; j + 4 <= inner; j += 4) {
            uint64x2_t low = vdupq_n_u64(0);
            uint64x2_t high = vdupq_n_u64(0);
            for (std::size_t k = 0; k < axis; ++k) {
                const uint32x4_t mask = vmvnq_u32(vceqq_f32(
                    vld1q_f32(slice + k * inner + j), zero));
                const uint32x4_t bits = vandq_u32(mask, ones);
                low = vaddq_u64(low, vmovl_u32(vget_low_u32(bits)));
                high = vaddq_u64(high, vmovl_u32(vget_high_u32(bits)));
            }
            vst1q_u64(out + j, low);
            vst1q_u64(out + j + 2, high);
        }
        for (; j < inner; ++j) {
            std::uint64_t total = 0;
            for (std::size_t k = 0; k < axis; ++k)
                if (slice[k * inner + j] != 0.0f)
                    ++total;
            out[j] = total;
        }
    }
}

void count_nonzero_axis_f64(const double *a, std::uint64_t *counts,
                            std::size_t outer, std::size_t axis,
                            std::size_t inner) {
    const float64x2_t zero = vdupq_n_f64(0.0);
    const uint64x2_t ones = vdupq_n_u64(1);
    for (std::size_t o = 0; o < outer; ++o) {
        const double *slice = a + o * axis * inner;
        std::uint64_t *out = counts + o * inner;
        std::size_t j = 0;
        for (; j + 2 <= inner; j += 2) {
            uint64x2_t accumulator = vdupq_n_u64(0);
            for (std::size_t k = 0; k < axis; ++k) {
                const uint64x2_t mask = vmvnq_u64(vceqq_f64(
                    vld1q_f64(slice + k * inner + j), zero));
                accumulator = vaddq_u64(
                    accumulator, vandq_u64(mask, ones));
            }
            vst1q_u64(out + j, accumulator);
        }
        for (; j < inner; ++j) {
            std::uint64_t total = 0;
            for (std::size_t k = 0; k < axis; ++k)
                if (slice[k * inner + j] != 0.0)
                    ++total;
            out[j] = total;
        }
    }
}

void tanh_f32(const float *a, float *out, std::size_t count) {
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4)
        vst1q_f32(out + i, tanh_f32x4(vld1q_f32(a + i)));
    for (; i < count; ++i)
        out[i] = std::tanh(a[i]);
}

void tanh_f64(const double *a, double *out, std::size_t count) {
    std::size_t i = 0;
    for (; i + 2 <= count; i += 2)
        vst1q_f64(out + i, tanh_f64x2(vld1q_f64(a + i)));
    for (; i < count; ++i)
        out[i] = std::tanh(a[i]);
}

void sin_f32(const float *a, float *out, std::size_t count) {
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        float32x4_t s;
        float32x4_t c;
        sincos_f32x4(vld1q_f32(a + i), &s, &c);
        vst1q_f32(out + i, s);
    }
    for (; i < count; ++i)
        out[i] = std::sin(a[i]);
}

void cos_f32(const float *a, float *out, std::size_t count) {
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        float32x4_t s;
        float32x4_t c;
        sincos_f32x4(vld1q_f32(a + i), &s, &c);
        vst1q_f32(out + i, c);
    }
    for (; i < count; ++i)
        out[i] = std::cos(a[i]);
}

void sin_f64(const double *a, double *out, std::size_t count) {
    std::size_t i = 0;
    for (; i + 2 <= count; i += 2) {
        float64x2_t s;
        float64x2_t c;
        sincos_f64x2(vld1q_f64(a + i), &s, &c);
        vst1q_f64(out + i, s);
    }
    for (; i < count; ++i)
        out[i] = std::sin(a[i]);
}

void cos_f64(const double *a, double *out, std::size_t count) {
    std::size_t i = 0;
    for (; i + 2 <= count; i += 2) {
        float64x2_t s;
        float64x2_t c;
        sincos_f64x2(vld1q_f64(a + i), &s, &c);
        vst1q_f64(out + i, c);
    }
    for (; i < count; ++i)
        out[i] = std::cos(a[i]);
}

void unary_f32(const float *a, float *out, std::size_t count, int op) {
    std::size_t i = 0;
    if (static_cast<tensor_unary_op>(op) == TENSOR_UNARY_ABS) {
        for (; i + 4 <= count; i += 4)
            vst1q_f32(out + i, vabsq_f32(vld1q_f32(a + i)));
        for (; i < count; ++i)
            out[i] = std::fabs(a[i]);
        return;
    }
    for (; i + 4 <= count; i += 4)
        vst1q_f32(out + i, vsqrtq_f32(vld1q_f32(a + i)));
    for (; i < count; ++i)
        out[i] = std::sqrt(a[i]);
}

void unary_f64(const double *a, double *out, std::size_t count, int op) {
    std::size_t i = 0;
    if (static_cast<tensor_unary_op>(op) == TENSOR_UNARY_ABS) {
        for (; i + 2 <= count; i += 2)
            vst1q_f64(out + i, vabsq_f64(vld1q_f64(a + i)));
        for (; i < count; ++i)
            out[i] = std::fabs(a[i]);
        return;
    }
    for (; i + 2 <= count; i += 2)
        vst1q_f64(out + i, vsqrtq_f64(vld1q_f64(a + i)));
    for (; i < count; ++i)
        out[i] = std::sqrt(a[i]);
}

void clamp_f32(const float *a, float *out, std::size_t count, bool has_min,
               float min_value, bool has_max, float max_value) {
    const float32x4_t low = vdupq_n_f32(min_value);
    const float32x4_t high = vdupq_n_f32(max_value);
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        float32x4_t values = vld1q_f32(a + i);
        if (has_min) {
            const uint32x4_t mask = vcltq_f32(values, low);
            values = vbslq_f32(mask, low, values);
        }
        if (has_max) {
            const uint32x4_t mask = vcgtq_f32(values, high);
            values = vbslq_f32(mask, high, values);
        }
        vst1q_f32(out + i, values);
    }
    for (; i < count; ++i) {
        float value = a[i];
        if (has_min && value < min_value)
            value = min_value;
        if (has_max && value > max_value)
            value = max_value;
        out[i] = value;
    }
}

void clamp_f64(const double *a, double *out, std::size_t count, bool has_min,
               double min_value, bool has_max, double max_value) {
    const float64x2_t low = vdupq_n_f64(min_value);
    const float64x2_t high = vdupq_n_f64(max_value);
    std::size_t i = 0;
    for (; i + 2 <= count; i += 2) {
        float64x2_t values = vld1q_f64(a + i);
        if (has_min) {
            const uint64x2_t mask = vcltq_f64(values, low);
            values = vbslq_f64(mask, low, values);
        }
        if (has_max) {
            const uint64x2_t mask = vcgtq_f64(values, high);
            values = vbslq_f64(mask, high, values);
        }
        vst1q_f64(out + i, values);
    }
    for (; i < count; ++i) {
        double value = a[i];
        if (has_min && value < min_value)
            value = min_value;
        if (has_max && value > max_value)
            value = max_value;
        out[i] = value;
    }
}

void lerp_f32(float *dst, const float *other, float self_factor,
              float other_factor, std::size_t count) {
    const float32x4_t a = vdupq_n_f32(self_factor);
    const float32x4_t b = vdupq_n_f32(other_factor);
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        const float32x4_t left = vmulq_f32(vld1q_f32(dst + i), a);
        const float32x4_t right = vmulq_f32(vld1q_f32(other + i), b);
        vst1q_f32(dst + i, vaddq_f32(left, right));
    }
    for (; i < count; ++i)
        dst[i] = dst[i] * self_factor + other[i] * other_factor;
}

void lerp_f64(double *dst, const double *other, double self_factor,
              double other_factor, std::size_t count) {
    const float64x2_t a = vdupq_n_f64(self_factor);
    const float64x2_t b = vdupq_n_f64(other_factor);
    std::size_t i = 0;
    for (; i + 2 <= count; i += 2) {
        const float64x2_t left = vmulq_f64(vld1q_f64(dst + i), a);
        const float64x2_t right = vmulq_f64(vld1q_f64(other + i), b);
        vst1q_f64(dst + i, vaddq_f64(left, right));
    }
    for (; i < count; ++i)
        dst[i] = dst[i] * self_factor + other[i] * other_factor;
}

void mul_add_f32(const float *a, const float *b, const float *c, float *out,
                 std::size_t count) {
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4)
        vst1q_f32(out + i,
                  vfmaq_f32(vld1q_f32(c + i), vld1q_f32(a + i),
                            vld1q_f32(b + i)));
    for (; i < count; ++i)
        out[i] = a[i] * b[i] + c[i];
}

void mul_add_f64(const double *a, const double *b, const double *c,
                 double *out, std::size_t count) {
    std::size_t i = 0;
    for (; i + 2 <= count; i += 2)
        vst1q_f64(out + i,
                  vfmaq_f64(vld1q_f64(c + i), vld1q_f64(a + i),
                            vld1q_f64(b + i)));
    for (; i < count; ++i)
        out[i] = a[i] * b[i] + c[i];
}

void scale_add_f32(const float *a, float factor, float addend, float *out,
                   std::size_t count) {
    const float32x4_t f = vdupq_n_f32(factor);
    const float32x4_t d = vdupq_n_f32(addend);
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4)
        vst1q_f32(out + i, vfmaq_f32(d, vld1q_f32(a + i), f));
    for (; i < count; ++i)
        out[i] = a[i] * factor + addend;
}

void scale_add_f64(const double *a, double factor, double addend, double *out,
                   std::size_t count) {
    const float64x2_t f = vdupq_n_f64(factor);
    const float64x2_t d = vdupq_n_f64(addend);
    std::size_t i = 0;
    for (; i + 2 <= count; i += 2)
        vst1q_f64(out + i, vfmaq_f64(d, vld1q_f64(a + i), f));
    for (; i < count; ++i)
        out[i] = a[i] * factor + addend;
}

double sum_squares_f32(const float *a, std::size_t count) {
    float64x2_t low = vdupq_n_f64(0.0);
    float64x2_t high = vdupq_n_f64(0.0);
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        const float32x4_t values = vld1q_f32(a + i);
        const float64x2_t low_d = vcvt_f64_f32(vget_low_f32(values));
        const float64x2_t high_d = vcvt_high_f64_f32(values);
        low = vfmaq_f64(low, low_d, low_d);
        high = vfmaq_f64(high, high_d, high_d);
    }
    double total = vgetq_lane_f64(low, 0) + vgetq_lane_f64(low, 1) +
                   vgetq_lane_f64(high, 0) + vgetq_lane_f64(high, 1);
    for (; i < count; ++i) {
        const double value = (double)a[i];
        total += value * value;
    }
    return total;
}

double sum_squares_f64(const double *a, std::size_t count) {
    float64x2_t accumulator = vdupq_n_f64(0.0);
    std::size_t i = 0;
    for (; i + 2 <= count; i += 2) {
        const float64x2_t values = vld1q_f64(a + i);
        accumulator = vfmaq_f64(accumulator, values, values);
    }
    double total = vgetq_lane_f64(accumulator, 0) +
                   vgetq_lane_f64(accumulator, 1);
    for (; i < count; ++i)
        total += a[i] * a[i];
    return total;
}

float dot_f32(const float *a, const float *b, std::size_t count) {
    float32x4_t accumulator = vdupq_n_f32(0.0f);
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4)
        accumulator = vfmaq_f32(accumulator, vld1q_f32(a + i),
                               vld1q_f32(b + i));
    float total = vaddvq_f32(accumulator);
    for (; i < count; ++i)
        total += a[i] * b[i];
    return total;
}

double dot_f64(const double *a, const double *b, std::size_t count) {
    float64x2_t accumulator = vdupq_n_f64(0.0);
    std::size_t i = 0;
    for (; i + 2 <= count; i += 2)
        accumulator = vfmaq_f64(accumulator, vld1q_f64(a + i),
                               vld1q_f64(b + i));
    double total = vaddvq_f64(accumulator);
    for (; i < count; ++i)
        total += a[i] * b[i];
    return total;
}

void axpy_f32(const float *a, float factor, float *out, std::size_t count) {
    const float32x4_t f = vdupq_n_f32(factor);
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4)
        vst1q_f32(out + i, vfmaq_f32(vld1q_f32(out + i), f, vld1q_f32(a + i)));
    for (; i < count; ++i)
        out[i] += factor * a[i];
}

void axpy_f64(const double *a, double factor, double *out,
              std::size_t count) {
    const float64x2_t f = vdupq_n_f64(factor);
    std::size_t i = 0;
    for (; i + 2 <= count; i += 2)
        vst1q_f64(out + i, vfmaq_f64(vld1q_f64(out + i), f, vld1q_f64(a + i)));
    for (; i < count; ++i)
        out[i] += factor * a[i];
}

void attention_row_f32(
    const float *q_row, const float *k, const float *v,
    const double *mask_row, const double *bias_row, float *out_row,
    std::size_t sk, std::size_t dim, std::size_t v_dim, float scale,
    bool causal, std::int64_t causal_offset, std::size_t qi, float *scores,
    float *accumulator) {
    const float neg_inf = -std::numeric_limits<float>::infinity();
    for (std::size_t t = 0; t < sk; ++t) {
        const bool blocked =
            (causal && static_cast<std::int64_t>(t) >
                            causal_offset + static_cast<std::int64_t>(qi)) ||
            (mask_row && mask_row[t] <= 0.0);
        float score = blocked ? neg_inf
                              : dot_f32(q_row, k + t * dim, dim) * scale;
        if (!blocked && bias_row)
            score += static_cast<float>(bias_row[t]);
        scores[t] = score;
    }
    float running_max = neg_inf;
    float running_sum = 0.0f;
    std::fill(accumulator, accumulator + v_dim, 0.0f);
    constexpr std::size_t kBlock = 64;
    for (std::size_t start = 0; start < sk; start += kBlock) {
        const std::size_t stop = std::min(sk, start + kBlock);
        float block_max = neg_inf;
        for (std::size_t t = start; t < stop; ++t)
            block_max = std::max(block_max, scores[t]);
        const float new_max = std::max(running_max, block_max);
        const float alpha = std::exp(running_max - new_max);
        running_sum *= alpha;
        for (std::size_t d = 0; d < v_dim; ++d)
            accumulator[d] *= alpha;
        for (std::size_t t = start; t < stop; ++t) {
            const float weight = std::exp(scores[t] - new_max);
            running_sum += weight;
            axpy_f32(v + t * v_dim, weight, accumulator, v_dim);
        }
        running_max = new_max;
    }
    const float inverse = 1.0f / running_sum;
    for (std::size_t d = 0; d < v_dim; ++d)
        out_row[d] = accumulator[d] * inverse;
}

void attention_row_f64(
    const double *q_row, const double *k, const double *v,
    const double *mask_row, const double *bias_row, double *out_row,
    std::size_t sk, std::size_t dim, std::size_t v_dim, double scale,
    bool causal, std::int64_t causal_offset, std::size_t qi, double *scores,
    double *accumulator) {
    const double neg_inf = -std::numeric_limits<double>::infinity();
    for (std::size_t t = 0; t < sk; ++t) {
        const bool blocked =
            (causal && static_cast<std::int64_t>(t) >
                            causal_offset + static_cast<std::int64_t>(qi)) ||
            (mask_row && mask_row[t] <= 0.0);
        double score = blocked ? neg_inf
                               : dot_f64(q_row, k + t * dim, dim) * scale;
        if (!blocked && bias_row)
            score += bias_row[t];
        scores[t] = score;
    }
    double running_max = neg_inf;
    double running_sum = 0.0;
    std::fill(accumulator, accumulator + v_dim, 0.0);
    constexpr std::size_t kBlock = 64;
    for (std::size_t start = 0; start < sk; start += kBlock) {
        const std::size_t stop = std::min(sk, start + kBlock);
        double block_max = neg_inf;
        for (std::size_t t = start; t < stop; ++t)
            block_max = std::max(block_max, scores[t]);
        const double new_max = std::max(running_max, block_max);
        const double alpha = std::exp(running_max - new_max);
        running_sum *= alpha;
        for (std::size_t d = 0; d < v_dim; ++d)
            accumulator[d] *= alpha;
        for (std::size_t t = start; t < stop; ++t) {
            const double weight = std::exp(scores[t] - new_max);
            running_sum += weight;
            axpy_f64(v + t * v_dim, weight, accumulator, v_dim);
        }
        running_max = new_max;
    }
    const double inverse = 1.0 / running_sum;
    for (std::size_t d = 0; d < v_dim; ++d)
        out_row[d] = accumulator[d] * inverse;
}

void attention_backward_batch_f32(
    const float *q, const float *k, const float *v, const float *output,
    const float *grad_output, const double *mask, const double *bias,
    float *dq, float *dk, float *dv, std::size_t q_len, std::size_t k_len,
    std::size_t dim, std::size_t v_dim, float scale, bool causal,
    std::int64_t causal_offset, float *scores, float *deltas) {
    for (std::size_t t = 0; t < k_len; ++t) {
        for (std::size_t d = 0; d < dim; ++d)
            dk[t * dim + d] = 0.0f;
        for (std::size_t d = 0; d < v_dim; ++d)
            dv[t * v_dim + d] = 0.0f;
    }
    const float neg_inf = -std::numeric_limits<float>::infinity();
    for (std::size_t qi = 0; qi < q_len; ++qi) {
        const float *q_row = q + qi * dim;
        const float *do_row = grad_output + qi * v_dim;
        const float *o_row = output + qi * v_dim;
        float largest = neg_inf;
        for (std::size_t t = 0; t < k_len; ++t) {
            const bool blocked =
                (causal && static_cast<std::int64_t>(t) >
                                causal_offset + static_cast<std::int64_t>(qi)) ||
                (mask && mask[t] <= 0.0);
            float score = blocked ? neg_inf : dot_f32(q_row, k + t * dim, dim) * scale;
            if (!blocked && bias)
                score += static_cast<float>(bias[t]);
            scores[t] = score;
            largest = std::max(largest, score);
        }
        float total = 0.0f;
        for (std::size_t t = 0; t < k_len; ++t) {
            scores[t] = std::exp(scores[t] - largest);
            total += scores[t];
        }
        if (total > 0.0f) {
            for (std::size_t t = 0; t < k_len; ++t)
                scores[t] /= total;
        }
        const float dot_out = dot_f32(do_row, o_row, v_dim);
        for (std::size_t t = 0; t < k_len; ++t) {
            if (scores[t] == 0.0f) {
                deltas[t] = 0.0f;
                continue;
            }
            const float dp = dot_f32(do_row, v + t * v_dim, v_dim);
            deltas[t] = scores[t] * (dp - dot_out);
        }
        float *dq_row = dq + qi * dim;
        for (std::size_t d = 0; d < dim; ++d)
            dq_row[d] = 0.0f;
        for (std::size_t t = 0; t < k_len; ++t) {
            if (deltas[t] != 0.0f) {
                axpy_f32(k + t * dim, deltas[t] * scale, dq_row, dim);
                axpy_f32(q_row, deltas[t] * scale, dk + t * dim, dim);
            }
            if (scores[t] != 0.0f)
                axpy_f32(do_row, scores[t], dv + t * v_dim, v_dim);
        }
    }
}

void attention_backward_batch_f64(
    const double *q, const double *k, const double *v, const double *output,
    const double *grad_output, const double *mask, const double *bias,
    double *dq, double *dk, double *dv, std::size_t q_len, std::size_t k_len,
    std::size_t dim, std::size_t v_dim, double scale, bool causal,
    std::int64_t causal_offset, double *scores, double *deltas) {
    for (std::size_t t = 0; t < k_len; ++t) {
        for (std::size_t d = 0; d < dim; ++d)
            dk[t * dim + d] = 0.0;
        for (std::size_t d = 0; d < v_dim; ++d)
            dv[t * v_dim + d] = 0.0;
    }
    const double neg_inf = -std::numeric_limits<double>::infinity();
    for (std::size_t qi = 0; qi < q_len; ++qi) {
        const double *q_row = q + qi * dim;
        const double *do_row = grad_output + qi * v_dim;
        const double *o_row = output + qi * v_dim;
        double largest = neg_inf;
        for (std::size_t t = 0; t < k_len; ++t) {
            const bool blocked =
                (causal && static_cast<std::int64_t>(t) >
                                causal_offset + static_cast<std::int64_t>(qi)) ||
                (mask && mask[t] <= 0.0);
            double score = blocked ? neg_inf : dot_f64(q_row, k + t * dim, dim) * scale;
            if (!blocked && bias)
                score += bias[t];
            scores[t] = score;
            largest = std::max(largest, score);
        }
        double total = 0.0;
        for (std::size_t t = 0; t < k_len; ++t) {
            scores[t] = std::exp(scores[t] - largest);
            total += scores[t];
        }
        if (total > 0.0) {
            for (std::size_t t = 0; t < k_len; ++t)
                scores[t] /= total;
        }
        const double dot_out = dot_f64(do_row, o_row, v_dim);
        for (std::size_t t = 0; t < k_len; ++t) {
            if (scores[t] == 0.0) {
                deltas[t] = 0.0;
                continue;
            }
            const double dp = dot_f64(do_row, v + t * v_dim, v_dim);
            deltas[t] = scores[t] * (dp - dot_out);
        }
        double *dq_row = dq + qi * dim;
        for (std::size_t d = 0; d < dim; ++d)
            dq_row[d] = 0.0;
        for (std::size_t t = 0; t < k_len; ++t) {
            if (deltas[t] != 0.0) {
                axpy_f64(k + t * dim, deltas[t] * scale, dq_row, dim);
                axpy_f64(q_row, deltas[t] * scale, dk + t * dim, dim);
            }
            if (scores[t] != 0.0)
                axpy_f64(do_row, scores[t], dv + t * v_dim, v_dim);
        }
    }
}

double sum_f32(const float *a, std::size_t count) {
    float64x2_t low = vdupq_n_f64(0.0);
    float64x2_t high = vdupq_n_f64(0.0);
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        const float32x4_t values = vld1q_f32(a + i);
        low = vaddq_f64(low, vcvt_f64_f32(vget_low_f32(values)));
        high = vaddq_f64(high, vcvt_f64_f32(vget_high_f32(values)));
    }
    double sum = vgetq_lane_f64(low, 0) + vgetq_lane_f64(low, 1) +
                 vgetq_lane_f64(high, 0) + vgetq_lane_f64(high, 1);
    for (; i < count; ++i)
        sum += (double)a[i];
    return sum;
}

double sum_f64(const double *a, std::size_t count) {
    float64x2_t accumulator = vdupq_n_f64(0.0);
    std::size_t i = 0;
    for (; i + 2 <= count; i += 2)
        accumulator = vaddq_f64(accumulator, vld1q_f64(a + i));
    double sum = vgetq_lane_f64(accumulator, 0) +
                 vgetq_lane_f64(accumulator, 1);
    for (; i < count; ++i)
        sum += a[i];
    return sum;
}

double min_f32(const float *a, std::size_t count) {
    if (count == 0)
        return 0.0;
    float32x4_t accumulator = vdupq_n_f32(a[0]);
    std::size_t i = 1;
    for (; i + 4 <= count; i += 4)
        accumulator = vminq_f32(accumulator, vld1q_f32(a + i));
    float lanes[4];
    vst1q_f32(lanes, accumulator);
    double result = (double)a[0];
    for (float value : lanes)
        result = std::fmin(result, (double)value);
    for (; i < count; ++i)
        result = std::fmin(result, (double)a[i]);
    return result;
}

double min_f64(const double *a, std::size_t count) {
    if (count == 0)
        return 0.0;
    float64x2_t accumulator = vdupq_n_f64(a[0]);
    std::size_t i = 1;
    for (; i + 2 <= count; i += 2)
        accumulator = vminq_f64(accumulator, vld1q_f64(a + i));
    double lanes[2];
    vst1q_f64(lanes, accumulator);
    double result = a[0];
    for (double value : lanes)
        result = std::fmin(result, value);
    for (; i < count; ++i)
        result = std::fmin(result, a[i]);
    return result;
}

double max_f32(const float *a, std::size_t count) {
    if (count == 0)
        return 0.0;
    float32x4_t accumulator = vdupq_n_f32(a[0]);
    std::size_t i = 1;
    for (; i + 4 <= count; i += 4)
        accumulator = vmaxq_f32(accumulator, vld1q_f32(a + i));
    float lanes[4];
    vst1q_f32(lanes, accumulator);
    double result = (double)a[0];
    for (float value : lanes)
        result = std::fmax(result, (double)value);
    for (; i < count; ++i)
        result = std::fmax(result, (double)a[i]);
    return result;
}

double max_f64(const double *a, std::size_t count) {
    if (count == 0)
        return 0.0;
    float64x2_t accumulator = vdupq_n_f64(a[0]);
    std::size_t i = 1;
    for (; i + 2 <= count; i += 2)
        accumulator = vmaxq_f64(accumulator, vld1q_f64(a + i));
    double lanes[2];
    vst1q_f64(lanes, accumulator);
    double result = a[0];
    for (double value : lanes)
        result = std::fmax(result, value);
    for (; i < count; ++i)
        result = std::fmax(result, a[i]);
    return result;
}

void matmul_f32(const float *a, const float *b, float *out, std::size_t m,
                std::size_t k, std::size_t n) {
    std::vector<double> row(n, 0.0);
    for (std::size_t i = 0; i < m; ++i) {
        std::fill(row.begin(), row.end(), 0.0);
        for (std::size_t p = 0; p < k; ++p) {
            const float64x2_t factor = vdupq_n_f64((double)a[i * k + p]);
            std::size_t j = 0;
            for (; j + 2 <= n; j += 2) {
                const float64x2_t values =
                    vcvt_f64_f32(vld1_f32(b + p * n + j));
                const float64x2_t accumulated = vld1q_f64(row.data() + j);
                vst1q_f64(row.data() + j,
                          vfmaq_f64(accumulated, factor, values));
            }
            for (; j < n; ++j)
                row[j] += (double)a[i * k + p] * (double)b[p * n + j];
        }
        for (std::size_t j = 0; j < n; ++j)
            out[i * n + j] = (float)row[j];
    }
}

void matmul_f64(const double *a, const double *b, double *out,
                std::size_t m, std::size_t k, std::size_t n) {
    std::vector<double> row(n, 0.0);
    for (std::size_t i = 0; i < m; ++i) {
        std::fill(row.begin(), row.end(), 0.0);
        for (std::size_t p = 0; p < k; ++p) {
            const float64x2_t factor = vdupq_n_f64(a[i * k + p]);
            std::size_t j = 0;
            for (; j + 2 <= n; j += 2) {
                const float64x2_t accumulated = vld1q_f64(row.data() + j);
                vst1q_f64(row.data() + j,
                          vfmaq_f64(accumulated, factor,
                                    vld1q_f64(b + p * n + j)));
            }
            for (; j < n; ++j)
                row[j] += a[i * k + p] * b[p * n + j];
        }
        std::copy(row.begin(), row.end(), out + i * n);
    }
}

void matmul_i8(const std::int8_t *a, const std::int8_t *b, std::int32_t *out,
               std::size_t m, std::size_t k, std::size_t n) {
    for (std::size_t i = 0; i < m; ++i) {
        std::size_t j = 0;
        for (; j + 16 <= n; j += 16) {
            int32x4_t acc0 = vdupq_n_s32(0);
            int32x4_t acc1 = vdupq_n_s32(0);
            int32x4_t acc2 = vdupq_n_s32(0);
            int32x4_t acc3 = vdupq_n_s32(0);
            for (std::size_t p = 0; p < k; ++p) {
                const int16x8_t a16 = vdupq_n_s16(a[i * k + p]);
                const int8x16_t bytes = vld1q_s8(b + p * n + j);
                const int16x8_t product0 = vmulq_s16(a16, vmovl_s8(
                    vget_low_s8(bytes)));
                const int16x8_t product1 = vmulq_s16(a16, vmovl_high_s8(
                    bytes));
                acc0 = vaddq_s32(acc0, vmovl_s16(vget_low_s16(product0)));
                acc1 = vaddq_s32(acc1, vmovl_high_s16(product0));
                acc2 = vaddq_s32(acc2, vmovl_s16(vget_low_s16(product1)));
                acc3 = vaddq_s32(acc3, vmovl_high_s16(product1));
            }
            vst1q_s32(out + i * n + j, acc0);
            vst1q_s32(out + i * n + j + 4, acc1);
            vst1q_s32(out + i * n + j + 8, acc2);
            vst1q_s32(out + i * n + j + 12, acc3);
        }
        for (; j + 8 <= n; j += 8) {
            int32x4_t acc0 = vdupq_n_s32(0);
            int32x4_t acc1 = vdupq_n_s32(0);
            for (std::size_t p = 0; p < k; ++p) {
                const int16x8_t a16 = vdupq_n_s16(a[i * k + p]);
                const int8x8_t bytes = vld1_s8(b + p * n + j);
                const int16x8_t product = vmulq_s16(a16, vmovl_s8(bytes));
                acc0 = vaddq_s32(acc0, vmovl_s16(vget_low_s16(product)));
                acc1 = vaddq_s32(acc1, vmovl_high_s16(product));
            }
            vst1q_s32(out + i * n + j, acc0);
            vst1q_s32(out + i * n + j + 4, acc1);
        }
        for (; j < n; ++j) {
            std::int32_t sum = 0;
            for (std::size_t p = 0; p < k; ++p)
                sum += static_cast<std::int32_t>(a[i * k + p]) *
                       static_cast<std::int32_t>(b[p * n + j]);
            out[i * n + j] = sum;
        }
    }
}

template <typename DstT, bool ColumnScale>
void store_scaled_i32x4_neon(int32x4_t acc, DstT *out, std::size_t index,
                             const double *scales, const double *bias,
                             double row_scale, double row_bias,
                             bool has_bias) {
    float64x2_t scale_low;
    float64x2_t scale_high;
    float64x2_t bias_low;
    float64x2_t bias_high;
    if constexpr (ColumnScale) {
        scale_low = vld1q_f64(scales + index);
        scale_high = vld1q_f64(scales + index + 2);
        if (has_bias) {
            bias_low = vld1q_f64(bias + index);
            bias_high = vld1q_f64(bias + index + 2);
        }
    } else {
        scale_low = vdupq_n_f64(row_scale);
        scale_high = scale_low;
        bias_low = vdupq_n_f64(row_bias);
        bias_high = bias_low;
    }
    const int32x2_t low_pair = vget_low_s32(acc);
    const int32x2_t high_pair = vget_high_s32(acc);
    float64x2_t low = vmulq_f64(
        vcvtq_f64_s64(vmovl_s32(low_pair)), scale_low);
    float64x2_t high = vmulq_f64(
        vcvtq_f64_s64(vmovl_s32(high_pair)), scale_high);
    if (has_bias) {
        low = vaddq_f64(low, bias_low);
        high = vaddq_f64(high, bias_high);
    }
    if constexpr (sizeof(DstT) == 4) {
        vst1_f32(out + index, vcvt_f32_f64(low));
        vst1_f32(out + index + 2, vcvt_f32_f64(high));
    } else {
        vst1q_f64(out + index, low);
        vst1q_f64(out + index + 2, high);
    }
}

template <typename DstT>
void depthwise_conv_i8_scaled_neon(
    const std::int8_t *x, const std::int8_t *weight, DstT *out,
    std::size_t batches, std::size_t channels, std::size_t height,
    std::size_t width, std::size_t kernel_h, std::size_t kernel_w,
    std::size_t padding, std::size_t dilation, std::size_t out_h,
    std::size_t out_w, const double *scales, const double *bias) {
    const bool has_bias = bias != nullptr;
    const long long out_w_limit = static_cast<long long>(out_w);
    auto clamp_index = [](long long value, long long limit) -> long long {
        if (value <= 0)
            return 0;
        if (value >= limit)
            return limit;
        return value;
    };
    long long safe_start = 0;
    long long safe_end = out_w_limit;
    for (std::size_t kw = 0; kw < kernel_w; ++kw) {
        const long long column_offset =
            static_cast<long long>(kw * dilation) -
            static_cast<long long>(padding);
        const long long start = clamp_index(-column_offset, out_w_limit);
        const long long end = clamp_index(
            static_cast<long long>(width) - column_offset, out_w_limit);
        if (start > safe_start)
            safe_start = start;
        if (end < safe_end)
            safe_end = end;
    }
    const std::size_t kernel_flat = kernel_h * kernel_w;
    for (std::size_t n = 0; n < batches; ++n) {
        for (std::size_t c = 0; c < channels; ++c) {
            const std::int8_t *plane =
                x + (n * channels + c) * height * width;
            const std::int8_t *weights = weight + c * kernel_flat;
            const double scale = scales[c];
            const double bias_value = has_bias ? bias[c] : 0.0;
            for (std::size_t oh = 0; oh < out_h; ++oh) {
                DstT *out_row =
                    out + ((n * channels + c) * out_h + oh) * out_w;
                std::size_t ow = 0;
                while (ow < static_cast<std::size_t>(safe_start)) {
                    depthwise_i8_scaled_pixel(
                        plane, weights, height, width, kernel_h, kernel_w,
                        padding, dilation, oh, ow, out_row + ow, scale,
                        bias_value, has_bias);
                    ++ow;
                }
                while (ow + 8 <= static_cast<std::size_t>(safe_end)) {
                    int32x4_t acc_low = vdupq_n_s32(0);
                    int32x4_t acc_high = vdupq_n_s32(0);
                    for (std::size_t kh = 0; kh < kernel_h; ++kh) {
                        const long long ih =
                            static_cast<long long>(oh) +
                            static_cast<long long>(kh * dilation) -
                            static_cast<long long>(padding);
                        if (ih < 0 ||
                            static_cast<std::size_t>(ih) >= height)
                            continue;
                        const std::int8_t *src_row =
                            plane + static_cast<std::size_t>(ih) * width;
                        for (std::size_t kw = 0; kw < kernel_w; ++kw) {
                            const long long column_offset =
                                static_cast<long long>(kw * dilation) -
                                static_cast<long long>(padding);
                            const std::size_t source_column =
                                static_cast<std::size_t>(
                                    static_cast<long long>(ow) +
                                    column_offset);
                            const int8x8_t bytes =
                                vld1_s8(src_row + source_column);
                            const int16x8_t wide = vmovl_s8(bytes);
                            const int32x4_t factor = vdupq_n_s32(
                                static_cast<int>(
                                    weights[kh * kernel_w + kw]));
                            acc_low = vaddq_s32(
                                acc_low,
                                vmulq_s32(vmovl_s16(vget_low_s16(wide)),
                                          factor));
                            acc_high = vaddq_s32(
                                acc_high,
                                vmulq_s32(vmovl_s16(vget_high_s16(wide)),
                                          factor));
                        }
                    }
                    store_scaled_i32x4_neon<DstT, false>(
                        acc_low, out_row, ow, nullptr, nullptr, scale,
                        bias_value, has_bias);
                    store_scaled_i32x4_neon<DstT, false>(
                        acc_high, out_row, ow + 4, nullptr, nullptr, scale,
                        bias_value, has_bias);
                    ow += 8;
                }
                while (ow < out_w) {
                    depthwise_i8_scaled_pixel(
                        plane, weights, height, width, kernel_h, kernel_w,
                        padding, dilation, oh, ow, out_row + ow, scale,
                        bias_value, has_bias);
                    ++ow;
                }
            }
        }
    }
}

template <typename DstT, bool ColumnScale>
void matmul_i8_scaled_neon(const std::int8_t *a, const std::int8_t *b,
                           DstT *out, std::size_t m, std::size_t k,
                           std::size_t n, const double *scales,
                           const double *bias, bool has_bias) {
    for (std::size_t i = 0; i < m; ++i) {
        double row_scale = 0.0;
        double row_bias = 0.0;
        if constexpr (!ColumnScale) {
            row_scale = scales[i];
            if (has_bias)
                row_bias = bias[i];
        }
        DstT *row_out = out + i * n;
        std::size_t j = 0;
        for (; j + 16 <= n; j += 16) {
            int32x4_t acc0 = vdupq_n_s32(0);
            int32x4_t acc1 = vdupq_n_s32(0);
            int32x4_t acc2 = vdupq_n_s32(0);
            int32x4_t acc3 = vdupq_n_s32(0);
            for (std::size_t p = 0; p < k; ++p) {
                const int16x8_t a16 = vdupq_n_s16(a[i * k + p]);
                const int8x16_t bytes = vld1q_s8(b + p * n + j);
                const int16x8_t product0 = vmulq_s16(
                    a16, vmovl_s8(vget_low_s8(bytes)));
                const int16x8_t product1 = vmulq_s16(
                    a16, vmovl_high_s8(bytes));
                acc0 = vaddq_s32(acc0, vmovl_s16(vget_low_s16(product0)));
                acc1 = vaddq_s32(acc1, vmovl_high_s16(product0));
                acc2 = vaddq_s32(acc2, vmovl_s16(vget_low_s16(product1)));
                acc3 = vaddq_s32(acc3, vmovl_high_s16(product1));
            }
            store_scaled_i32x4_neon<DstT, ColumnScale>(
                acc0, row_out, j, scales, bias, row_scale, row_bias,
                has_bias);
            store_scaled_i32x4_neon<DstT, ColumnScale>(
                acc1, row_out, j + 4, scales, bias, row_scale, row_bias,
                has_bias);
            store_scaled_i32x4_neon<DstT, ColumnScale>(
                acc2, row_out, j + 8, scales, bias, row_scale, row_bias,
                has_bias);
            store_scaled_i32x4_neon<DstT, ColumnScale>(
                acc3, row_out, j + 12, scales, bias, row_scale, row_bias,
                has_bias);
        }
        for (; j + 8 <= n; j += 8) {
            int32x4_t acc0 = vdupq_n_s32(0);
            int32x4_t acc1 = vdupq_n_s32(0);
            for (std::size_t p = 0; p < k; ++p) {
                const int16x8_t a16 = vdupq_n_s16(a[i * k + p]);
                const int8x8_t bytes = vld1_s8(b + p * n + j);
                const int16x8_t product = vmulq_s16(a16, vmovl_s8(bytes));
                acc0 = vaddq_s32(acc0, vmovl_s16(vget_low_s16(product)));
                acc1 = vaddq_s32(acc1, vmovl_high_s16(product));
            }
            store_scaled_i32x4_neon<DstT, ColumnScale>(
                acc0, row_out, j, scales, bias, row_scale, row_bias,
                has_bias);
            store_scaled_i32x4_neon<DstT, ColumnScale>(
                acc1, row_out, j + 4, scales, bias, row_scale, row_bias,
                has_bias);
        }
        for (; j < n; ++j) {
            std::int32_t sum = 0;
            for (std::size_t p = 0; p < k; ++p)
                sum += static_cast<std::int32_t>(a[i * k + p]) *
                       static_cast<std::int32_t>(b[p * n + j]);
            double scale = row_scale;
            double offset = row_bias;
            if constexpr (ColumnScale) {
                scale = scales[j];
                if (has_bias)
                    offset = bias[j];
            }
            double value = static_cast<double>(sum) * scale;
            if (has_bias)
                value += offset;
            row_out[j] = static_cast<DstT>(value);
        }
    }
}

/* i32 matmul with i64 accumulation: vmull widens 2 lanes at a time. */
bool matmul_i32(const std::int32_t *a, const std::int32_t *b,
                std::int32_t *out, std::size_t m, std::size_t k,
                std::size_t n) {
    for (std::size_t i = 0; i < m; ++i) {
        std::size_t j = 0;
        for (; j + 4 <= n; j += 4) {
            int64x2_t even = vdupq_n_s64(0);
            int64x2_t odd = vdupq_n_s64(0);
            int64x2_t overflow = vdupq_n_s64(0);
            for (std::size_t p = 0; p < k; ++p) {
                const int32x4_t av = vdupq_n_s32(a[i * k + p]);
                const int32x4_t bv = vld1q_s32(b + p * n + j);
                const int64x2_t even_product =
                    vmull_s32(vget_low_s32(av), vget_low_s32(bv));
                const int64x2_t even_sum = vaddq_s64(even, even_product);
                overflow = vorrq_s64(
                    overflow,
                    vcltq_s64(
                        vbicq_s64(veorq_s64(even_sum, even),
                                  veorq_s64(even, even_product)),
                        vdupq_n_s64(0)));
                even = even_sum;
                const int64x2_t odd_product = vmull_high_s32(av, bv);
                const int64x2_t odd_sum = vaddq_s64(odd, odd_product);
                overflow = vorrq_s64(
                    overflow,
                    vcltq_s64(
                        vbicq_s64(veorq_s64(odd_sum, odd),
                                  veorq_s64(odd, odd_product)),
                        vdupq_n_s64(0)));
                odd = odd_sum;
            }
            if (vgetq_lane_s64(overflow, 0) != 0 ||
                vgetq_lane_s64(overflow, 1) != 0)
                return false;
            const std::int64_t minimum =
                std::numeric_limits<std::int32_t>::min();
            const std::int64_t maximum =
                std::numeric_limits<std::int32_t>::max();
            for (int t = 0; t < 2; ++t) {
                const std::int64_t even_value = vgetq_lane_s64(even, t);
                const std::int64_t odd_value = vgetq_lane_s64(odd, t);
                if (even_value < minimum || even_value > maximum ||
                    odd_value < minimum || odd_value > maximum)
                    return false;
                out[i * n + j + 2 * t] = static_cast<std::int32_t>(even_value);
                out[i * n + j + 2 * t + 1] =
                    static_cast<std::int32_t>(odd_value);
            }
        }
        for (; j < n; ++j) {
            std::int64_t sum = 0;
            for (std::size_t p = 0; p < k; ++p) {
                std::int64_t product = 0;
                if (!checked_mul_i64_simd(a[i * k + p], b[p * n + j],
                                          &product) ||
                    !checked_add_i64_simd(sum, product, &sum))
                    return false;
            }
            if (sum < std::numeric_limits<std::int32_t>::min() ||
                sum > std::numeric_limits<std::int32_t>::max())
                return false;
            out[i * n + j] = static_cast<std::int32_t>(sum);
        }
    }
    return true;
}

void matmul_f16(const std::uint16_t *a, const std::uint16_t *b,
                std::uint16_t *out, std::size_t m, std::size_t k,
                std::size_t n) {
    std::vector<float> row(k, 0.0f);
    for (std::size_t i = 0; i < m; ++i) {
        for (std::size_t p = 0; p < k; ++p)
            row[p] = tensor_half_to_float(a[i * k + p]);
        std::size_t j = 0;
        for (; j + 8 <= n; j += 8) {
            float32x4_t acc0 = vdupq_n_f32(0.0f);
            float32x4_t acc1 = vdupq_n_f32(0.0f);
            for (std::size_t p = 0; p < k; ++p) {
                const float32x4_t factor = vdupq_n_f32(row[p]);
                const uint16x8_t bytes = vld1q_u16(b + p * n + j);
                acc0 = vfmaq_f32(
                    acc0, factor,
                    vcvt_f32_f16(vreinterpret_f16_u16(
                        vget_low_u16(bytes))));
                acc1 = vfmaq_f32(
                    acc1, factor,
                    vcvt_f32_f16(vreinterpret_f16_u16(
                        vget_high_u16(bytes))));
            }
            vst1q_u16(out + i * n + j,
                      vreinterpretq_u16_f16(
                          vcombine_f16(vcvt_f16_f32(acc0),
                                       vcvt_f16_f32(acc1))));
        }
        for (; j + 4 <= n; j += 4) {
            float32x4_t acc = vdupq_n_f32(0.0f);
            for (std::size_t p = 0; p < k; ++p) {
                const uint16x4_t bytes = vld1_u16(b + p * n + j);
                acc = vfmaq_f32(
                    acc, vdupq_n_f32(row[p]),
                    vcvt_f32_f16(vreinterpret_f16_u16(bytes)));
            }
            vst1_u16(out + i * n + j,
                     vreinterpret_u16_f16(vcvt_f16_f32(acc)));
        }
        for (; j < n; ++j) {
            float sum = 0.0f;
            for (std::size_t p = 0; p < k; ++p)
                sum = std::fma(row[p], tensor_half_to_float(b[p * n + j]),
                               sum);
            out[i * n + j] = tensor_float_to_half(sum);
        }
    }
}

float32x4_t load_bf16(const std::uint16_t *p) {
    const uint16x4_t packed = vld1_u16(p);
    const uint32x4_t wide = vmovl_u16(packed);
    return vreinterpretq_f32_u32(vshlq_n_u32(wide, 16));
}

void store_bf16(std::uint16_t *p, float32x4_t value) {
    uint32x4_t bits = vreinterpretq_u32_f32(value);
    const uint32x4_t lsb =
        vandq_u32(vshrq_n_u32(bits, 16), vdupq_n_u32(1));
    bits = vaddq_u32(bits, vaddq_u32(vdupq_n_u32(0x7FFF), lsb));
    bits = vshrq_n_u32(bits, 16);
    vst1_u16(p, vqmovn_u32(bits));
}

void matmul_bf16(const std::uint16_t *a, const std::uint16_t *b,
                 std::uint16_t *out, std::size_t m, std::size_t k,
                 std::size_t n) {
    std::vector<float> row(k, 0.0f);
    for (std::size_t i = 0; i < m; ++i) {
        for (std::size_t p = 0; p < k; ++p)
            row[p] = tensor_bf16_to_float(a[i * k + p]);
        std::size_t j = 0;
        for (; j + 8 <= n; j += 8) {
            float32x4_t acc0 = vdupq_n_f32(0.0f);
            float32x4_t acc1 = vdupq_n_f32(0.0f);
            for (std::size_t p = 0; p < k; ++p) {
                const float32x4_t factor = vdupq_n_f32(row[p]);
                acc0 = vfmaq_f32(acc0, factor, load_bf16(b + p * n + j));
                acc1 = vfmaq_f32(acc1, factor,
                                load_bf16(b + p * n + j + 4));
            }
            store_bf16(out + i * n + j, acc0);
            store_bf16(out + i * n + j + 4, acc1);
        }
        for (; j + 4 <= n; j += 4) {
            float32x4_t acc = vdupq_n_f32(0.0f);
            for (std::size_t p = 0; p < k; ++p)
                acc = vfmaq_f32(acc, vdupq_n_f32(row[p]),
                               load_bf16(b + p * n + j));
            store_bf16(out + i * n + j, acc);
        }
        for (; j < n; ++j) {
            float sum = 0.0f;
            for (std::size_t p = 0; p < k; ++p)
                sum = std::fma(row[p], tensor_bf16_to_float(b[p * n + j]),
                               sum);
            out[i * n + j] = tensor_float_to_bf16(sum);
        }
    }
}

float32x4_t apply_binary(float32x4_t left, float32x4_t right, int op) {
    switch (op) {
        case TENSOR_ADD: return vaddq_f32(left, right);
        case TENSOR_SUB: return vsubq_f32(left, right);
        case TENSOR_MUL: return vmulq_f32(left, right);
        case TENSOR_DIV: return vdivq_f32(left, right);
    }
    return left;
}

void binary_f16(const std::uint16_t *a, const std::uint16_t *b,
                std::uint16_t *out, std::size_t count, int op) {
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8) {
        const uint16x8_t left_packed = vld1q_u16(a + i);
        const uint16x8_t right_packed = vld1q_u16(b + i);
        const float32x4_t left0 =
            vcvt_f32_f16(vreinterpret_f16_u16(vget_low_u16(left_packed)));
        const float32x4_t left1 =
            vcvt_f32_f16(vreinterpret_f16_u16(vget_high_u16(left_packed)));
        const float32x4_t right0 =
            vcvt_f32_f16(vreinterpret_f16_u16(vget_low_u16(right_packed)));
        const float32x4_t right1 =
            vcvt_f32_f16(vreinterpret_f16_u16(vget_high_u16(right_packed)));
        vst1q_u16(out + i,
                  vreinterpretq_u16_f16(
                      vcombine_f16(vcvt_f16_f32(apply_binary(left0, right0, op)),
                                   vcvt_f16_f32(
                                       apply_binary(left1, right1, op)))));
    }
    for (; i < count; ++i) {
        const float left = tensor_half_to_float(a[i]);
        const float right = tensor_half_to_float(b[i]);
        float result = left;
        switch (op) {
            case TENSOR_ADD: result = left + right; break;
            case TENSOR_SUB: result = left - right; break;
            case TENSOR_MUL: result = left * right; break;
            case TENSOR_DIV: result = left / right; break;
        }
        out[i] = tensor_float_to_half(result);
    }
}

void binary_bf16(const std::uint16_t *a, const std::uint16_t *b,
                 std::uint16_t *out, std::size_t count, int op) {
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4)
        store_bf16(out + i,
                   apply_binary(load_bf16(a + i), load_bf16(b + i), op));
    for (; i < count; ++i) {
        const float left = tensor_bf16_to_float(a[i]);
        const float right = tensor_bf16_to_float(b[i]);
        float result = left;
        switch (op) {
            case TENSOR_ADD: result = left + right; break;
            case TENSOR_SUB: result = left - right; break;
            case TENSOR_MUL: result = left * right; break;
            case TENSOR_DIV: result = left / right; break;
        }
        out[i] = tensor_float_to_bf16(result);
    }
}

void scale_f16(const std::uint16_t *a, float factor, std::uint16_t *out,
               std::size_t count) {
    const float32x4_t scale = vdupq_n_f32(factor);
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8) {
        const uint16x8_t packed = vld1q_u16(a + i);
        const float32x4_t values0 =
            vcvt_f32_f16(vreinterpret_f16_u16(vget_low_u16(packed)));
        const float32x4_t values1 =
            vcvt_f32_f16(vreinterpret_f16_u16(vget_high_u16(packed)));
        vst1q_u16(out + i,
                  vreinterpretq_u16_f16(
                      vcombine_f16(vcvt_f16_f32(vmulq_f32(values0, scale)),
                                   vcvt_f16_f32(
                                       vmulq_f32(values1, scale)))));
    }
    for (; i < count; ++i)
        out[i] = tensor_float_to_half(tensor_half_to_float(a[i]) * factor);
}

void scale_bf16(const std::uint16_t *a, float factor, std::uint16_t *out,
                std::size_t count) {
    const float32x4_t scale = vdupq_n_f32(factor);
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4)
        store_bf16(out + i, vmulq_f32(load_bf16(a + i), scale));
    for (; i < count; ++i)
        out[i] = tensor_float_to_bf16(tensor_bf16_to_float(a[i]) * factor);
}

double horizontal_sum_f32(float32x4_t values) {
    const float64x2_t low = vcvt_f64_f32(vget_low_f32(values));
    const float64x2_t high = vcvt_f64_f32(vget_high_f32(values));
    const float64x2_t total = vaddq_f64(low, high);
    return vgetq_lane_f64(total, 0) + vgetq_lane_f64(total, 1);
}

double sum_f16(const std::uint16_t *a, std::size_t count) {
    double sum = 0.0;
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8) {
        const uint16x8_t packed = vld1q_u16(a + i);
        sum += horizontal_sum_f32(
            vcvt_f32_f16(vreinterpret_f16_u16(vget_low_u16(packed))));
        sum += horizontal_sum_f32(
            vcvt_f32_f16(vreinterpret_f16_u16(vget_high_u16(packed))));
    }
    for (; i < count; ++i)
        sum += static_cast<double>(tensor_half_to_float(a[i]));
    return sum;
}

double sum_bf16(const std::uint16_t *a, std::size_t count) {
    double sum = 0.0;
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4)
        sum += horizontal_sum_f32(load_bf16(a + i));
    for (; i < count; ++i)
        sum += static_cast<double>(tensor_bf16_to_float(a[i]));
    return sum;
}

double min_f16(const std::uint16_t *a, std::size_t count) {
    if (count == 0)
        return 0.0;
    float32x4_t acc = vdupq_n_f32(tensor_half_to_float(a[0]));
    std::size_t i = 1;
    for (; i + 4 <= count; i += 4)
        acc = vminq_f32(acc, vcvt_f32_f16(vreinterpret_f16_u16(
                                  vld1_u16(a + i))));
    float lanes[4];
    vst1q_f32(lanes, acc);
    double result = static_cast<double>(tensor_half_to_float(a[0]));
    for (float value : lanes)
        result = std::fmin(result, static_cast<double>(value));
    for (; i < count; ++i)
        result = std::fmin(
            result, static_cast<double>(tensor_half_to_float(a[i])));
    return result;
}

double max_f16(const std::uint16_t *a, std::size_t count) {
    if (count == 0)
        return 0.0;
    float32x4_t acc = vdupq_n_f32(tensor_half_to_float(a[0]));
    std::size_t i = 1;
    for (; i + 4 <= count; i += 4)
        acc = vmaxq_f32(acc, vcvt_f32_f16(vreinterpret_f16_u16(
                                  vld1_u16(a + i))));
    float lanes[4];
    vst1q_f32(lanes, acc);
    double result = static_cast<double>(tensor_half_to_float(a[0]));
    for (float value : lanes)
        result = std::fmax(result, static_cast<double>(value));
    for (; i < count; ++i)
        result = std::fmax(
            result, static_cast<double>(tensor_half_to_float(a[i])));
    return result;
}

double min_bf16(const std::uint16_t *a, std::size_t count) {
    if (count == 0)
        return 0.0;
    float32x4_t acc = vdupq_n_f32(tensor_bf16_to_float(a[0]));
    std::size_t i = 1;
    for (; i + 4 <= count; i += 4)
        acc = vminq_f32(acc, load_bf16(a + i));
    float lanes[4];
    vst1q_f32(lanes, acc);
    double result = static_cast<double>(tensor_bf16_to_float(a[0]));
    for (float value : lanes)
        result = std::fmin(result, static_cast<double>(value));
    for (; i < count; ++i)
        result = std::fmin(
            result, static_cast<double>(tensor_bf16_to_float(a[i])));
    return result;
}

double max_bf16(const std::uint16_t *a, std::size_t count) {
    if (count == 0)
        return 0.0;
    float32x4_t acc = vdupq_n_f32(tensor_bf16_to_float(a[0]));
    std::size_t i = 1;
    for (; i + 4 <= count; i += 4)
        acc = vmaxq_f32(acc, load_bf16(a + i));
    float lanes[4];
    vst1q_f32(lanes, acc);
    double result = static_cast<double>(tensor_bf16_to_float(a[0]));
    for (float value : lanes)
        result = std::fmax(result, static_cast<double>(value));
    for (; i < count; ++i)
        result = std::fmax(
            result, static_cast<double>(tensor_bf16_to_float(a[i])));
    return result;
}

std::uint64_t sum_u8(const std::uint8_t *a, std::size_t count) {
    uint64x2_t low = vdupq_n_u64(0);
    uint64x2_t high = vdupq_n_u64(0);
    std::size_t i = 0;
    for (; i + 16 <= count; i += 16) {
        const uint32x4_t pairs = vpaddlq_u16(
            vpaddlq_u8(vld1q_u8(a + i)));
        low = vaddw_u32(low, vget_low_u32(pairs));
        high = vaddw_u32(high, vget_high_u32(pairs));
    }
    std::uint64_t total = vgetq_lane_u64(low, 0) + vgetq_lane_u64(low, 1) +
                          vgetq_lane_u64(high, 0) + vgetq_lane_u64(high, 1);
    for (; i < count; ++i)
        total += a[i];
    return total;
}

std::uint64_t sum_u16(const std::uint16_t *a, std::size_t count) {
    uint64x2_t low = vdupq_n_u64(0);
    uint64x2_t high = vdupq_n_u64(0);
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8) {
        const uint32x4_t pairs = vpaddlq_u16(vld1q_u16(a + i));
        low = vaddw_u32(low, vget_low_u32(pairs));
        high = vaddw_u32(high, vget_high_u32(pairs));
    }
    std::uint64_t total = vgetq_lane_u64(low, 0) + vgetq_lane_u64(low, 1) +
                          vgetq_lane_u64(high, 0) + vgetq_lane_u64(high, 1);
    for (; i < count; ++i)
        total += a[i];
    return total;
}

std::uint64_t sum_u32(const std::uint32_t *a, std::size_t count) {
    uint64x2_t low = vdupq_n_u64(0);
    uint64x2_t high = vdupq_n_u64(0);
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        const uint32x4_t values = vld1q_u32(a + i);
        low = vaddw_u32(low, vget_low_u32(values));
        high = vaddw_u32(high, vget_high_u32(values));
    }
    std::uint64_t total = vgetq_lane_u64(low, 0) + vgetq_lane_u64(low, 1) +
                          vgetq_lane_u64(high, 0) + vgetq_lane_u64(high, 1);
    for (; i < count; ++i)
        total += a[i];
    return total;
}

std::uint64_t min_u8(const std::uint8_t *a, std::size_t count) {
    if (count == 0)
        return 0;
    uint8x16_t accumulator = vdupq_n_u8(0xFF);
    std::size_t i = 0;
    for (; i + 16 <= count; i += 16)
        accumulator = vminq_u8(accumulator, vld1q_u8(a + i));
    std::uint8_t lanes[16];
    vst1q_u8(lanes, accumulator);
    std::uint64_t result = 0xFF;
    for (std::uint8_t lane : lanes)
        result = std::min<std::uint64_t>(result, lane);
    for (; i < count; ++i)
        result = std::min<std::uint64_t>(result, a[i]);
    return result;
}

std::uint64_t max_u8(const std::uint8_t *a, std::size_t count) {
    if (count == 0)
        return 0;
    uint8x16_t accumulator = vdupq_n_u8(0);
    std::size_t i = 0;
    for (; i + 16 <= count; i += 16)
        accumulator = vmaxq_u8(accumulator, vld1q_u8(a + i));
    std::uint8_t lanes[16];
    vst1q_u8(lanes, accumulator);
    std::uint64_t result = 0;
    for (std::uint8_t lane : lanes)
        result = std::max<std::uint64_t>(result, lane);
    for (; i < count; ++i)
        result = std::max<std::uint64_t>(result, a[i]);
    return result;
}

std::uint64_t min_u16(const std::uint16_t *a, std::size_t count) {
    if (count == 0)
        return 0;
    uint16x8_t accumulator = vdupq_n_u16(0xFFFF);
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8)
        accumulator = vminq_u16(accumulator, vld1q_u16(a + i));
    std::uint16_t lanes[8];
    vst1q_u16(lanes, accumulator);
    std::uint64_t result = 0xFFFF;
    for (std::uint16_t lane : lanes)
        result = std::min<std::uint64_t>(result, lane);
    for (; i < count; ++i)
        result = std::min<std::uint64_t>(result, a[i]);
    return result;
}

std::uint64_t max_u16(const std::uint16_t *a, std::size_t count) {
    if (count == 0)
        return 0;
    uint16x8_t accumulator = vdupq_n_u16(0);
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8)
        accumulator = vmaxq_u16(accumulator, vld1q_u16(a + i));
    std::uint16_t lanes[8];
    vst1q_u16(lanes, accumulator);
    std::uint64_t result = 0;
    for (std::uint16_t lane : lanes)
        result = std::max<std::uint64_t>(result, lane);
    for (; i < count; ++i)
        result = std::max<std::uint64_t>(result, a[i]);
    return result;
}

std::uint64_t min_u32(const std::uint32_t *a, std::size_t count) {
    if (count == 0)
        return 0;
    uint32x4_t accumulator = vdupq_n_u32(0xFFFFFFFFu);
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4)
        accumulator = vminq_u32(accumulator, vld1q_u32(a + i));
    std::uint32_t lanes[4];
    vst1q_u32(lanes, accumulator);
    std::uint64_t result = 0xFFFFFFFFu;
    for (std::uint32_t lane : lanes)
        result = std::min<std::uint64_t>(result, lane);
    for (; i < count; ++i)
        result = std::min<std::uint64_t>(result, a[i]);
    return result;
}

std::uint64_t max_u32(const std::uint32_t *a, std::size_t count) {
    if (count == 0)
        return 0;
    uint32x4_t accumulator = vdupq_n_u32(0);
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4)
        accumulator = vmaxq_u32(accumulator, vld1q_u32(a + i));
    std::uint32_t lanes[4];
    vst1q_u32(lanes, accumulator);
    std::uint64_t result = 0;
    for (std::uint32_t lane : lanes)
        result = std::max<std::uint64_t>(result, lane);
    for (; i < count; ++i)
        result = std::max<std::uint64_t>(result, a[i]);
    return result;
}

void matmul_u8(const std::uint8_t *a, const std::uint8_t *b,
               std::int32_t *out, std::size_t m, std::size_t k,
               std::size_t n) {
    for (std::size_t i = 0; i < m; ++i) {
        std::size_t j = 0;
        for (; j + 16 <= n; j += 16) {
            uint32x4_t acc0 = vdupq_n_u32(0);
            uint32x4_t acc1 = vdupq_n_u32(0);
            uint32x4_t acc2 = vdupq_n_u32(0);
            uint32x4_t acc3 = vdupq_n_u32(0);
            for (std::size_t p = 0; p < k; ++p) {
                const uint16x8_t a16 =
                    vdupq_n_u16(a[i * k + p]);
                const uint8x16_t bytes = vld1q_u8(b + p * n + j);
                const uint16x8_t product0 = vmulq_u16(a16, vmovl_u8(
                    vget_low_u8(bytes)));
                const uint16x8_t product1 = vmulq_u16(a16, vmovl_high_u8(
                    bytes));
                acc0 = vaddq_u32(acc0, vmovl_u16(vget_low_u16(product0)));
                acc1 = vaddq_u32(acc1, vmovl_high_u16(product0));
                acc2 = vaddq_u32(acc2, vmovl_u16(vget_low_u16(product1)));
                acc3 = vaddq_u32(acc3, vmovl_high_u16(product1));
            }
            vst1q_u32(reinterpret_cast<std::uint32_t *>(out + i * n + j),
                      acc0);
            vst1q_u32(
                reinterpret_cast<std::uint32_t *>(out + i * n + j + 4), acc1);
            vst1q_u32(
                reinterpret_cast<std::uint32_t *>(out + i * n + j + 8), acc2);
            vst1q_u32(
                reinterpret_cast<std::uint32_t *>(out + i * n + j + 12), acc3);
        }
        for (; j + 8 <= n; j += 8) {
            uint32x4_t acc0 = vdupq_n_u32(0);
            uint32x4_t acc1 = vdupq_n_u32(0);
            for (std::size_t p = 0; p < k; ++p) {
                const uint16x8_t a16 = vdupq_n_u16(a[i * k + p]);
                const uint8x8_t bytes = vld1_u8(b + p * n + j);
                const uint16x8_t product = vmulq_u16(a16, vmovl_u8(bytes));
                acc0 = vaddq_u32(acc0, vmovl_u16(vget_low_u16(product)));
                acc1 = vaddq_u32(acc1, vmovl_high_u16(product));
            }
            vst1q_u32(reinterpret_cast<std::uint32_t *>(out + i * n + j),
                      acc0);
            vst1q_u32(
                reinterpret_cast<std::uint32_t *>(out + i * n + j + 4), acc1);
        }
        for (; j < n; ++j) {
            std::int32_t sum = 0;
            for (std::size_t p = 0; p < k; ++p)
                sum += static_cast<std::int32_t>(a[i * k + p]) *
                       static_cast<std::int32_t>(b[p * n + j]);
            out[i * n + j] = sum;
        }
    }
}

inline uint32x4_t simd_c64_conj_mask_neon() {
    uint32x4_t mask = vdupq_n_u32(0);
    mask = vsetq_lane_u32(0x80000000u, mask, 1);
    mask = vsetq_lane_u32(0x80000000u, mask, 3);
    return mask;
}

inline uint64x2_t simd_c128_conj_mask_neon() {
    const uint64x2_t mask = vdupq_n_u64(0);
    return vsetq_lane_u64(0x8000000000000000ULL, mask, 1);
}

inline float32x4_t simd_c64_mul_neon(float32x4_t left,
                                      float32x4_t right) {
    const float32x4_t left_re = vtrn1q_f32(left, left);
    const float32x4_t left_im = vtrn2q_f32(left, left);
    const float32x4_t right_re = vtrn1q_f32(right, right);
    const float32x4_t right_im = vtrn2q_f32(right, right);
    const float32x4_t real_value =
        vsubq_f32(vmulq_f32(left_re, right_re),
                  vmulq_f32(left_im, right_im));
    const float32x4_t imag_value =
        vaddq_f32(vmulq_f32(left_re, right_im),
                  vmulq_f32(left_im, right_re));
    return vtrn1q_f32(real_value, imag_value);
}

inline float64x2_t simd_c128_mul_neon(float64x2_t left,
                                       float64x2_t right) {
    const float64x2_t left_re = vtrn1q_f64(left, left);
    const float64x2_t left_im = vtrn2q_f64(left, left);
    const float64x2_t right_re = vtrn1q_f64(right, right);
    const float64x2_t right_im = vtrn2q_f64(right, right);
    const float64x2_t real_value =
        vsubq_f64(vmulq_f64(left_re, right_re),
                  vmulq_f64(left_im, right_im));
    const float64x2_t imag_value =
        vaddq_f64(vmulq_f64(left_re, right_im),
                  vmulq_f64(left_im, right_re));
    return vtrn1q_f64(real_value, imag_value);
}

void add_c64_neon(const float *a, const float *b, float *out,
                  std::size_t count) {
    std::size_t i = 0;
    for (; i + 2 <= count; i += 2) {
        vst1q_f32(out + 2 * i,
                  vaddq_f32(vld1q_f32(a + 2 * i), vld1q_f32(b + 2 * i)));
    }
    for (; i < count; ++i) {
        out[2 * i] = a[2 * i] + b[2 * i];
        out[2 * i + 1] = a[2 * i + 1] + b[2 * i + 1];
    }
}

void sub_c64_neon(const float *a, const float *b, float *out,
                  std::size_t count) {
    std::size_t i = 0;
    for (; i + 2 <= count; i += 2) {
        vst1q_f32(out + 2 * i,
                  vsubq_f32(vld1q_f32(a + 2 * i), vld1q_f32(b + 2 * i)));
    }
    for (; i < count; ++i) {
        out[2 * i] = a[2 * i] - b[2 * i];
        out[2 * i + 1] = a[2 * i + 1] - b[2 * i + 1];
    }
}

void mul_c64_neon(const float *a, const float *b, float *out,
                  std::size_t count) {
    std::size_t i = 0;
    for (; i + 2 <= count; i += 2) {
        vst1q_f32(out + 2 * i,
                  simd_c64_mul_neon(vld1q_f32(a + 2 * i),
                                    vld1q_f32(b + 2 * i)));
    }
    for (; i < count; ++i) {
        const double ar = static_cast<double>(a[2 * i]);
        const double ai = static_cast<double>(a[2 * i + 1]);
        const double br = static_cast<double>(b[2 * i]);
        const double bi = static_cast<double>(b[2 * i + 1]);
        out[2 * i] = static_cast<float>(ar * br - ai * bi);
        out[2 * i + 1] = static_cast<float>(ar * bi + ai * br);
    }
}

void div_c64_neon(const float *a, const float *b, float *out,
                  std::size_t count) {
    const float32x4_t zero = vdupq_n_f32(0.0f);
    const uint32x4_t conj_mask = simd_c64_conj_mask_neon();
    std::size_t i = 0;
    for (; i + 2 <= count; i += 2) {
        const float32x4_t left = vld1q_f32(a + 2 * i);
        const float32x4_t right = vld1q_f32(b + 2 * i);
        const float32x4_t conjugate = vreinterpretq_f32_u32(
            veorq_u32(vreinterpretq_u32_f32(right), conj_mask));
        const float32x4_t numerator = simd_c64_mul_neon(left, conjugate);
        const float32x4_t right_re = vtrn1q_f32(right, right);
        const float32x4_t right_im = vtrn2q_f32(right, right);
        const float32x4_t denominator =
            vaddq_f32(vmulq_f32(right_re, right_re),
                      vmulq_f32(right_im, right_im));
        const float32x4_t quotient = vdivq_f32(numerator, denominator);
        const uint32x4_t is_zero = vceqq_f32(denominator, zero);
        vst1q_f32(out + 2 * i,
                  vbslq_f32(is_zero, zero, quotient));
    }
    for (; i < count; ++i) {
        const double ar = static_cast<double>(a[2 * i]);
        const double ai = static_cast<double>(a[2 * i + 1]);
        const double br = static_cast<double>(b[2 * i]);
        const double bi = static_cast<double>(b[2 * i + 1]);
        const double denominator = br * br + bi * bi;
        double real_value = 0.0;
        double imag_value = 0.0;
        if (denominator != 0.0) {
            real_value = (ar * br + ai * bi) / denominator;
            imag_value = (ai * br - ar * bi) / denominator;
        }
        out[2 * i] = static_cast<float>(real_value);
        out[2 * i + 1] = static_cast<float>(imag_value);
    }
}

void add_c128_neon(const double *a, const double *b, double *out,
                   std::size_t count) {
    std::size_t i = 0;
    for (; i < count; ++i)
        vst1q_f64(out + 2 * i,
                  vaddq_f64(vld1q_f64(a + 2 * i), vld1q_f64(b + 2 * i)));
}

void sub_c128_neon(const double *a, const double *b, double *out,
                   std::size_t count) {
    std::size_t i = 0;
    for (; i < count; ++i)
        vst1q_f64(out + 2 * i,
                  vsubq_f64(vld1q_f64(a + 2 * i), vld1q_f64(b + 2 * i)));
}

void mul_c128_neon(const double *a, const double *b, double *out,
                   std::size_t count) {
    std::size_t i = 0;
    for (; i < count; ++i) {
        vst1q_f64(out + 2 * i,
                  simd_c128_mul_neon(vld1q_f64(a + 2 * i),
                                     vld1q_f64(b + 2 * i)));
    }
}

void div_c128_neon(const double *a, const double *b, double *out,
                   std::size_t count) {
    const float64x2_t zero = vdupq_n_f64(0.0);
    const uint64x2_t conj_mask = simd_c128_conj_mask_neon();
    std::size_t i = 0;
    for (; i < count; ++i) {
        const float64x2_t left = vld1q_f64(a + 2 * i);
        const float64x2_t right = vld1q_f64(b + 2 * i);
        const float64x2_t conjugate = vreinterpretq_f64_u64(
            veorq_u64(vreinterpretq_u64_f64(right), conj_mask));
        const float64x2_t numerator = simd_c128_mul_neon(left, conjugate);
        const float64x2_t right_re = vtrn1q_f64(right, right);
        const float64x2_t right_im = vtrn2q_f64(right, right);
        const float64x2_t denominator =
            vaddq_f64(vmulq_f64(right_re, right_re),
                      vmulq_f64(right_im, right_im));
        const float64x2_t quotient = vdivq_f64(numerator, denominator);
        const uint64x2_t is_zero = vceqq_f64(denominator, zero);
        vst1q_f64(out + 2 * i, vbslq_f64(is_zero, zero, quotient));
    }
}

void conj_c64_neon(const float *a, float *out, std::size_t count) {
    const uint32x4_t mask = simd_c64_conj_mask_neon();
    std::size_t i = 0;
    for (; i + 2 <= count; i += 2) {
        const uint32x4_t values =
            vreinterpretq_u32_f32(vld1q_f32(a + 2 * i));
        vst1q_f32(out + 2 * i,
                  vreinterpretq_f32_u32(veorq_u32(values, mask)));
    }
    for (; i < count; ++i) {
        out[2 * i] = a[2 * i];
        out[2 * i + 1] = -a[2 * i + 1];
    }
}

void conj_c128_neon(const double *a, double *out, std::size_t count) {
    const uint64x2_t mask = simd_c128_conj_mask_neon();
    std::size_t i = 0;
    for (; i < count; ++i) {
        const uint64x2_t values =
            vreinterpretq_u64_f64(vld1q_f64(a + 2 * i));
        vst1q_f64(out + 2 * i,
                  vreinterpretq_f64_u64(veorq_u64(values, mask)));
    }
}

bool any_zero_denom_c64_neon(const float *b, std::size_t count) {
    const float32x4_t zero = vdupq_n_f32(0.0f);
    std::size_t i = 0;
    for (; i + 2 <= count; i += 2) {
        const float32x4_t values = vld1q_f32(b + 2 * i);
        const float32x4_t re = vtrn1q_f32(values, values);
        const float32x4_t im = vtrn2q_f32(values, values);
        const float32x4_t denominator =
            vaddq_f32(vmulq_f32(re, re), vmulq_f32(im, im));
        const uint32x4_t is_zero = vceqq_f32(denominator, zero);
        if (vgetq_lane_u32(is_zero, 0) != 0 ||
            vgetq_lane_u32(is_zero, 2) != 0)
            return true;
    }
    for (; i < count; ++i) {
        const double re = static_cast<double>(b[2 * i]);
        const double im = static_cast<double>(b[2 * i + 1]);
        if (re * re + im * im == 0.0)
            return true;
    }
    return false;
}

bool any_zero_denom_c128_neon(const double *b, std::size_t count) {
    const float64x2_t zero = vdupq_n_f64(0.0);
    for (std::size_t i = 0; i < count; ++i) {
        const float64x2_t values = vld1q_f64(b + 2 * i);
        const float64x2_t re = vtrn1q_f64(values, values);
        const float64x2_t im = vtrn2q_f64(values, values);
        const float64x2_t denominator =
            vaddq_f64(vmulq_f64(re, re), vmulq_f64(im, im));
        const uint64x2_t is_zero = vceqq_f64(denominator, zero);
        if (vgetq_lane_u64(is_zero, 0) != 0)
            return true;
    }
    return false;
}

void from_parts_c64_neon(const float *real, const float *imag, float *out,
                         std::size_t count) {
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        const float32x4_t re = vld1q_f32(real + i);
        const float32x4_t im = vld1q_f32(imag + i);
        vst1q_f32(out + 2 * i, vzip1q_f32(re, im));
        vst1q_f32(out + 2 * i + 4, vzip2q_f32(re, im));
    }
    for (; i < count; ++i) {
        out[2 * i] = real[i];
        out[2 * i + 1] = imag[i];
    }
}

void from_parts_c128_neon(const double *real, const double *imag,
                          double *out, std::size_t count) {
    std::size_t i = 0;
    for (; i + 2 <= count; i += 2) {
        const float64x2_t re = vld1q_f64(real + i);
        const float64x2_t im = vld1q_f64(imag + i);
        vst1q_f64(out + 2 * i, vtrn1q_f64(re, im));
        vst1q_f64(out + 2 * i + 2, vtrn2q_f64(re, im));
    }
    for (; i < count; ++i) {
        out[2 * i] = real[i];
        out[2 * i + 1] = imag[i];
    }
}

void real_part_c64_neon(const float *a, float *out, std::size_t count) {
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        const float32x4_t first = vld1q_f32(a + 2 * i);
        const float32x4_t second = vld1q_f32(a + 2 * i + 4);
        vst1q_f32(out + i, vuzp1q_f32(first, second));
    }
    for (; i < count; ++i)
        out[i] = a[2 * i];
}

void imag_part_c64_neon(const float *a, float *out, std::size_t count) {
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        const float32x4_t first = vld1q_f32(a + 2 * i);
        const float32x4_t second = vld1q_f32(a + 2 * i + 4);
        vst1q_f32(out + i, vuzp2q_f32(first, second));
    }
    for (; i < count; ++i)
        out[i] = a[2 * i + 1];
}

void real_part_c128_neon(const double *a, double *out, std::size_t count) {
    std::size_t i = 0;
    for (; i + 2 <= count; i += 2) {
        const float64x2_t first = vld1q_f64(a + 2 * i);
        const float64x2_t second = vld1q_f64(a + 2 * i + 2);
        vst1q_f64(out + i, vtrn1q_f64(first, second));
    }
    for (; i < count; ++i)
        out[i] = a[2 * i];
}

void imag_part_c128_neon(const double *a, double *out, std::size_t count) {
    std::size_t i = 0;
    for (; i + 2 <= count; i += 2) {
        const float64x2_t first = vld1q_f64(a + 2 * i);
        const float64x2_t second = vld1q_f64(a + 2 * i + 2);
        vst1q_f64(out + i, vtrn2q_f64(first, second));
    }
    for (; i < count; ++i)
        out[i] = a[2 * i + 1];
}

void matmul_c64_neon(const float *a, const float *b, float *out,
                     std::size_t m, std::size_t k, std::size_t n) {
    std::vector<double> row_re(n, 0.0);
    std::vector<double> row_im(n, 0.0);
    for (std::size_t i = 0; i < m; ++i) {
        std::fill(row_re.begin(), row_re.end(), 0.0);
        std::fill(row_im.begin(), row_im.end(), 0.0);
        for (std::size_t p = 0; p < k; ++p) {
            const double left_re =
                static_cast<double>(a[2 * (i * k + p)]);
            const double left_im =
                static_cast<double>(a[2 * (i * k + p) + 1]);
            const float64x2_t vr = vdupq_n_f64(left_re);
            const float64x2_t vi = vdupq_n_f64(left_im);
            const float64x2_t vni = vnegq_f64(vi);
            const float *brow = b + 2 * p * n;
            std::size_t j = 0;
            for (; j + 4 <= n; j += 4) {
                const float32x4_t first = vld1q_f32(brow + 2 * j);
                const float32x4_t second = vld1q_f32(brow + 2 * j + 4);
                const float32x4_t re4 = vuzp1q_f32(first, second);
                const float32x4_t im4 = vuzp2q_f32(first, second);
                const float64x2_t bre0 =
                    vcvt_f64_f32(vget_low_f32(re4));
                const float64x2_t bre1 =
                    vcvt_f64_f32(vget_high_f32(re4));
                const float64x2_t bim0 =
                    vcvt_f64_f32(vget_low_f32(im4));
                const float64x2_t bim1 =
                    vcvt_f64_f32(vget_high_f32(im4));
                float64x2_t r0 = vld1q_f64(row_re.data() + j);
                float64x2_t i0 = vld1q_f64(row_im.data() + j);
                r0 = vfmaq_f64(vfmaq_f64(r0, vr, bre0), vni, bim0);
                i0 = vfmaq_f64(vfmaq_f64(i0, vr, bim0), vi, bre0);
                vst1q_f64(row_re.data() + j, r0);
                vst1q_f64(row_im.data() + j, i0);
                float64x2_t r1 = vld1q_f64(row_re.data() + j + 2);
                float64x2_t i1 = vld1q_f64(row_im.data() + j + 2);
                r1 = vfmaq_f64(vfmaq_f64(r1, vr, bre1), vni, bim1);
                i1 = vfmaq_f64(vfmaq_f64(i1, vr, bim1), vi, bre1);
                vst1q_f64(row_re.data() + j + 2, r1);
                vst1q_f64(row_im.data() + j + 2, i1);
            }
            for (; j < n; ++j) {
                const double right_re =
                    static_cast<double>(brow[2 * j]);
                const double right_im =
                    static_cast<double>(brow[2 * j + 1]);
                row_re[j] += left_re * right_re - left_im * right_im;
                row_im[j] += left_re * right_im + left_im * right_re;
            }
        }
        float *target = out + 2 * i * n;
        std::size_t j = 0;
        for (; j + 4 <= n; j += 4) {
            const float32x4_t re4 = vcombine_f32(
                vcvt_f32_f64(vld1q_f64(row_re.data() + j)),
                vcvt_f32_f64(vld1q_f64(row_re.data() + j + 2)));
            const float32x4_t im4 = vcombine_f32(
                vcvt_f32_f64(vld1q_f64(row_im.data() + j)),
                vcvt_f32_f64(vld1q_f64(row_im.data() + j + 2)));
            vst1q_f32(target + 2 * j, vzip1q_f32(re4, im4));
            vst1q_f32(target + 2 * j + 4, vzip2q_f32(re4, im4));
        }
        for (; j < n; ++j) {
            target[2 * j] = static_cast<float>(row_re[j]);
            target[2 * j + 1] = static_cast<float>(row_im[j]);
        }
    }
}

void matmul_c128_neon(const double *a, const double *b, double *out,
                      std::size_t m, std::size_t k, std::size_t n) {
    std::vector<double> row_re(n, 0.0);
    std::vector<double> row_im(n, 0.0);
    for (std::size_t i = 0; i < m; ++i) {
        std::fill(row_re.begin(), row_re.end(), 0.0);
        std::fill(row_im.begin(), row_im.end(), 0.0);
        for (std::size_t p = 0; p < k; ++p) {
            const double left_re = a[2 * (i * k + p)];
            const double left_im = a[2 * (i * k + p) + 1];
            const float64x2_t vr = vdupq_n_f64(left_re);
            const float64x2_t vi = vdupq_n_f64(left_im);
            const float64x2_t vni = vnegq_f64(vi);
            const double *brow = b + 2 * p * n;
            std::size_t j = 0;
            for (; j + 2 <= n; j += 2) {
                const float64x2_t b0 = vld1q_f64(brow + 2 * j);
                const float64x2_t b1 = vld1q_f64(brow + 2 * j + 2);
                const float64x2_t bre = vtrn1q_f64(b0, b1);
                const float64x2_t bim = vtrn2q_f64(b0, b1);
                float64x2_t re = vld1q_f64(row_re.data() + j);
                float64x2_t im = vld1q_f64(row_im.data() + j);
                re = vfmaq_f64(vfmaq_f64(re, vr, bre), vni, bim);
                im = vfmaq_f64(vfmaq_f64(im, vr, bim), vi, bre);
                vst1q_f64(row_re.data() + j, re);
                vst1q_f64(row_im.data() + j, im);
            }
            for (; j < n; ++j) {
                const double right_re = brow[2 * j];
                const double right_im = brow[2 * j + 1];
                row_re[j] += left_re * right_re - left_im * right_im;
                row_im[j] += left_re * right_im + left_im * right_re;
            }
        }
        double *target = out + 2 * i * n;
        std::size_t j = 0;
        for (; j + 2 <= n; j += 2) {
            const float64x2_t re = vld1q_f64(row_re.data() + j);
            const float64x2_t im = vld1q_f64(row_im.data() + j);
            vst1q_f64(target + 2 * j, vtrn1q_f64(re, im));
            vst1q_f64(target + 2 * j + 2, vtrn2q_f64(re, im));
        }
        for (; j < n; ++j) {
            target[2 * j] = row_re[j];
            target[2 * j + 1] = row_im[j];
        }
    }
}

void jacobi_dots_f64_neon(const double *x, const double *y,
                          std::size_t count, double *xx, double *yy,
                          double *xy) {
    float64x2_t sum_xx = vdupq_n_f64(0.0);
    float64x2_t sum_yy = vdupq_n_f64(0.0);
    float64x2_t sum_xy = vdupq_n_f64(0.0);
    std::size_t i = 0;
    for (; i + 2 <= count; i += 2) {
        const float64x2_t vx = vld1q_f64(x + i);
        const float64x2_t vy = vld1q_f64(y + i);
        sum_xx = vaddq_f64(sum_xx, vmulq_f64(vx, vx));
        sum_yy = vaddq_f64(sum_yy, vmulq_f64(vy, vy));
        sum_xy = vaddq_f64(sum_xy, vmulq_f64(vx, vy));
    }
    double dot_xx =
        vgetq_lane_f64(sum_xx, 0) + vgetq_lane_f64(sum_xx, 1);
    double dot_yy =
        vgetq_lane_f64(sum_yy, 0) + vgetq_lane_f64(sum_yy, 1);
    double dot_xy =
        vgetq_lane_f64(sum_xy, 0) + vgetq_lane_f64(sum_xy, 1);
    for (; i < count; ++i) {
        dot_xx += x[i] * x[i];
        dot_yy += y[i] * y[i];
        dot_xy += x[i] * y[i];
    }
    *xx = dot_xx;
    *yy = dot_yy;
    *xy = dot_xy;
}

void jacobi_rotate_f64_neon(double *x, double *y, std::size_t count,
                            double c, double s) {
    const float64x2_t vc = vdupq_n_f64(c);
    const float64x2_t vs = vdupq_n_f64(s);
    std::size_t i = 0;
    for (; i + 2 <= count; i += 2) {
        const float64x2_t vx = vld1q_f64(x + i);
        const float64x2_t vy = vld1q_f64(y + i);
        vst1q_f64(x + i,
                  vsubq_f64(vmulq_f64(vc, vx), vmulq_f64(vs, vy)));
        vst1q_f64(y + i,
                  vaddq_f64(vmulq_f64(vs, vx), vmulq_f64(vc, vy)));
    }
    for (; i < count; ++i) {
        const double vx = x[i];
        const double vy = y[i];
        x[i] = c * vx - s * vy;
        y[i] = s * vx + c * vy;
    }
}

double max_abs_f32_neon(const float *a, std::size_t count) {
    float32x4_t accumulator = vdupq_n_f32(0.0f);
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4)
        accumulator = vmaxq_f32(accumulator, vabsq_f32(vld1q_f32(a + i)));
    float lanes[4];
    vst1q_f32(lanes, accumulator);
    double maximum = 0.0;
    for (float value : lanes)
        maximum = std::fmax(maximum, static_cast<double>(value));
    for (; i < count; ++i)
        maximum = std::fmax(maximum, std::fabs(static_cast<double>(a[i])));
    return maximum;
}

double max_abs_f64_neon(const double *a, std::size_t count) {
    float64x2_t accumulator = vdupq_n_f64(0.0);
    std::size_t i = 0;
    for (; i + 2 <= count; i += 2)
        accumulator = vmaxq_f64(accumulator, vabsq_f64(vld1q_f64(a + i)));
    double lanes[2];
    vst1q_f64(lanes, accumulator);
    double maximum = std::fmax(lanes[0], lanes[1]);
    for (; i < count; ++i)
        maximum = std::fmax(maximum, std::fabs(a[i]));
    return maximum;
}

void max_abs_axis_f32_neon(const float *a, std::size_t outer,
                           std::size_t axis, double *max_out) {
    std::size_t j = 0;
    for (; j + 4 <= axis; j += 4) {
        float32x4_t accumulator = vdupq_n_f32(0.0f);
        for (std::size_t o = 0; o < outer; ++o)
            accumulator =
                vmaxq_f32(accumulator,
                          vabsq_f32(vld1q_f32(a + o * axis + j)));
        float lanes[4];
        vst1q_f32(lanes, accumulator);
        for (std::size_t k = 0; k < 4; ++k)
            max_out[j + k] = static_cast<double>(lanes[k]);
    }
    for (; j < axis; ++j) {
        double maximum = 0.0;
        for (std::size_t o = 0; o < outer; ++o)
            maximum =
                std::fmax(maximum,
                          std::fabs(static_cast<double>(a[o * axis + j])));
        max_out[j] = maximum;
    }
}

void max_abs_axis_f64_neon(const double *a, std::size_t outer,
                           std::size_t axis, double *max_out) {
    std::size_t j = 0;
    for (; j + 2 <= axis; j += 2) {
        float64x2_t accumulator = vdupq_n_f64(0.0);
        for (std::size_t o = 0; o < outer; ++o)
            accumulator =
                vmaxq_f64(accumulator,
                          vabsq_f64(vld1q_f64(a + o * axis + j)));
        double lanes[2];
        vst1q_f64(lanes, accumulator);
        max_out[j] = lanes[0];
        max_out[j + 1] = lanes[1];
    }
    for (; j < axis; ++j) {
        double maximum = 0.0;
        for (std::size_t o = 0; o < outer; ++o)
            maximum = std::fmax(maximum, std::fabs(a[o * axis + j]));
        max_out[j] = maximum;
    }
}

inline int32x2_t quantize_i8x2_neon(float64x2_t scaled, int qmax) {
    const float64x2_t limit = vdupq_n_f64(static_cast<double>(qmax));
    const float64x2_t neg_limit = vdupq_n_f64(-static_cast<double>(qmax));
    float64x2_t rounded = vrndaq_f64(scaled);
    rounded = vmaxq_f64(neg_limit, vminq_f64(limit, rounded));
    return vqmovn_s64(vcvtq_s64_f64(rounded));
}

inline void store_i8x2_neon(std::int8_t *out, int32x2_t codes) {
    std::int32_t lanes[2];
    vst1_s32(lanes, codes);
    out[0] = static_cast<std::int8_t>(lanes[0]);
    out[1] = static_cast<std::int8_t>(lanes[1]);
}

void quantize_i8_f32_neon(const float *a, std::int8_t *out,
                          std::size_t count, double scale, int qmax) {
    const float64x2_t vscale = vdupq_n_f64(scale);
    std::size_t i = 0;
    for (; i + 2 <= count; i += 2) {
        const float64x2_t values = vcvt_f64_f32(vld1_f32(a + i));
        const int32x2_t codes =
            quantize_i8x2_neon(vdivq_f64(values, vscale), qmax);
        store_i8x2_neon(out + i, codes);
    }
    for (; i < count; ++i) {
        long long code = static_cast<long long>(
            std::llround(static_cast<double>(a[i]) / scale));
        if (code > qmax)
            code = qmax;
        if (code < -qmax)
            code = -qmax;
        out[i] = static_cast<std::int8_t>(code);
    }
}

void quantize_i8_f64_neon(const double *a, std::int8_t *out,
                          std::size_t count, double scale, int qmax) {
    const float64x2_t vscale = vdupq_n_f64(scale);
    std::size_t i = 0;
    for (; i + 2 <= count; i += 2) {
        const float64x2_t values = vld1q_f64(a + i);
        const int32x2_t codes =
            quantize_i8x2_neon(vdivq_f64(values, vscale), qmax);
        store_i8x2_neon(out + i, codes);
    }
    for (; i < count; ++i) {
        long long code = static_cast<long long>(
            std::llround(a[i] / scale));
        if (code > qmax)
            code = qmax;
        if (code < -qmax)
            code = -qmax;
        out[i] = static_cast<std::int8_t>(code);
    }
}

void quantize_i8_axis_f32_neon(const float *a, std::int8_t *out,
                               std::size_t outer, std::size_t axis,
                               const double *scales, int qmax) {
    for (std::size_t o = 0; o < outer; ++o) {
        const float *row = a + o * axis;
        std::int8_t *target = out + o * axis;
        std::size_t j = 0;
        for (; j + 2 <= axis; j += 2) {
            const float64x2_t values = vcvt_f64_f32(vld1_f32(row + j));
            const float64x2_t vscale = vld1q_f64(scales + j);
            const int32x2_t codes =
                quantize_i8x2_neon(vdivq_f64(values, vscale), qmax);
            store_i8x2_neon(target + j, codes);
        }
        for (; j < axis; ++j) {
            long long code = static_cast<long long>(
                std::llround(static_cast<double>(row[j]) / scales[j]));
            if (code > qmax)
                code = qmax;
            if (code < -qmax)
                code = -qmax;
            target[j] = static_cast<std::int8_t>(code);
        }
    }
}

void quantize_i8_axis_f64_neon(const double *a, std::int8_t *out,
                               std::size_t outer, std::size_t axis,
                               const double *scales, int qmax) {
    for (std::size_t o = 0; o < outer; ++o) {
        const double *row = a + o * axis;
        std::int8_t *target = out + o * axis;
        std::size_t j = 0;
        for (; j + 2 <= axis; j += 2) {
            const float64x2_t values = vld1q_f64(row + j);
            const float64x2_t vscale = vld1q_f64(scales + j);
            const int32x2_t codes =
                quantize_i8x2_neon(vdivq_f64(values, vscale), qmax);
            store_i8x2_neon(target + j, codes);
        }
        for (; j < axis; ++j) {
            long long code = static_cast<long long>(
                std::llround(row[j] / scales[j]));
            if (code > qmax)
                code = qmax;
            if (code < -qmax)
                code = -qmax;
            target[j] = static_cast<std::int8_t>(code);
        }
    }
}

inline float64x2_t dequantize_i32_pair_neon(int32x2_t values,
                                             float64x2_t scale) {
    return vmulq_f64(vcvtq_f64_s64(vmovl_s32(values)), scale);
}

inline void dequantize_store_f32_neon(float *out, int32x2_t values,
                                      float64x2_t scale) {
    const float64x2_t converted = dequantize_i32_pair_neon(values, scale);
    vst1_f32(out, vcvt_f32_f64(converted));
}

inline void dequantize_store_f64_neon(double *out, int32x2_t values,
                                      float64x2_t scale) {
    vst1q_f64(out, dequantize_i32_pair_neon(values, scale));
}

void dequantize_i8_f32_neon(const std::int8_t *a, float *out,
                            std::size_t count, double scale) {
    const float64x2_t vscale = vdupq_n_f64(scale);
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8) {
        const int16x8_t wide16 = vmovl_s8(vld1_s8(a + i));
        const int32x4_t low32 = vmovl_s16(vget_low_s16(wide16));
        const int32x4_t high32 = vmovl_s16(vget_high_s16(wide16));
        dequantize_store_f32_neon(out + i, vget_low_s32(low32), vscale);
        dequantize_store_f32_neon(out + i + 2, vget_high_s32(low32),
                                  vscale);
        dequantize_store_f32_neon(out + i + 4, vget_low_s32(high32),
                                  vscale);
        dequantize_store_f32_neon(out + i + 6, vget_high_s32(high32),
                                  vscale);
    }
    for (; i < count; ++i)
        out[i] = static_cast<float>(
            static_cast<double>(a[i]) * scale);
}

void dequantize_i8_f64_neon(const std::int8_t *a, double *out,
                            std::size_t count, double scale) {
    const float64x2_t vscale = vdupq_n_f64(scale);
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8) {
        const int16x8_t wide16 = vmovl_s8(vld1_s8(a + i));
        const int32x4_t low32 = vmovl_s16(vget_low_s16(wide16));
        const int32x4_t high32 = vmovl_s16(vget_high_s16(wide16));
        dequantize_store_f64_neon(out + i, vget_low_s32(low32), vscale);
        dequantize_store_f64_neon(out + i + 2, vget_high_s32(low32),
                                  vscale);
        dequantize_store_f64_neon(out + i + 4, vget_low_s32(high32),
                                  vscale);
        dequantize_store_f64_neon(out + i + 6, vget_high_s32(high32),
                                  vscale);
    }
    for (; i < count; ++i)
        out[i] = static_cast<double>(a[i]) * scale;
}

void dequantize_i32_f32_neon(const std::int32_t *a, float *out,
                             std::size_t count, double scale) {
    const float64x2_t vscale = vdupq_n_f64(scale);
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        const int32x4_t values = vld1q_s32(a + i);
        dequantize_store_f32_neon(out + i, vget_low_s32(values), vscale);
        dequantize_store_f32_neon(out + i + 2, vget_high_s32(values),
                                  vscale);
    }
    for (; i < count; ++i)
        out[i] = static_cast<float>(
            static_cast<double>(a[i]) * scale);
}

void dequantize_i32_f64_neon(const std::int32_t *a, double *out,
                             std::size_t count, double scale) {
    const float64x2_t vscale = vdupq_n_f64(scale);
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        const int32x4_t values = vld1q_s32(a + i);
        dequantize_store_f64_neon(out + i, vget_low_s32(values), vscale);
        dequantize_store_f64_neon(out + i + 2, vget_high_s32(values),
                                  vscale);
    }
    for (; i < count; ++i)
        out[i] = static_cast<double>(a[i]) * scale;
}

void dequantize_axis_i8_f32_neon(const std::int8_t *a, float *out,
                                 std::size_t outer, std::size_t axis,
                                 const double *scales) {
    for (std::size_t o = 0; o < outer; ++o) {
        const std::int8_t *row = a + o * axis;
        float *target = out + o * axis;
        std::size_t j = 0;
        for (; j + 8 <= axis; j += 8) {
            const int16x8_t wide16 = vmovl_s8(vld1_s8(row + j));
            const int32x4_t low32 = vmovl_s16(vget_low_s16(wide16));
            const int32x4_t high32 = vmovl_s16(vget_high_s16(wide16));
            dequantize_store_f32_neon(target + j, vget_low_s32(low32),
                                      vld1q_f64(scales + j));
            dequantize_store_f32_neon(target + j + 2,
                                      vget_high_s32(low32),
                                      vld1q_f64(scales + j + 2));
            dequantize_store_f32_neon(target + j + 4,
                                      vget_low_s32(high32),
                                      vld1q_f64(scales + j + 4));
            dequantize_store_f32_neon(target + j + 6,
                                      vget_high_s32(high32),
                                      vld1q_f64(scales + j + 6));
        }
        for (; j < axis; ++j)
            target[j] = static_cast<float>(
                static_cast<double>(row[j]) * scales[j]);
    }
}

void dequantize_axis_i8_f64_neon(const std::int8_t *a, double *out,
                                 std::size_t outer, std::size_t axis,
                                 const double *scales) {
    for (std::size_t o = 0; o < outer; ++o) {
        const std::int8_t *row = a + o * axis;
        double *target = out + o * axis;
        std::size_t j = 0;
        for (; j + 8 <= axis; j += 8) {
            const int16x8_t wide16 = vmovl_s8(vld1_s8(row + j));
            const int32x4_t low32 = vmovl_s16(vget_low_s16(wide16));
            const int32x4_t high32 = vmovl_s16(vget_high_s16(wide16));
            dequantize_store_f64_neon(target + j, vget_low_s32(low32),
                                      vld1q_f64(scales + j));
            dequantize_store_f64_neon(target + j + 2,
                                      vget_high_s32(low32),
                                      vld1q_f64(scales + j + 2));
            dequantize_store_f64_neon(target + j + 4,
                                      vget_low_s32(high32),
                                      vld1q_f64(scales + j + 4));
            dequantize_store_f64_neon(target + j + 6,
                                      vget_high_s32(high32),
                                      vld1q_f64(scales + j + 6));
        }
        for (; j < axis; ++j)
            target[j] = static_cast<double>(row[j]) * scales[j];
    }
}

void dequantize_axis_i32_f32_neon(const std::int32_t *a, float *out,
                                  std::size_t outer, std::size_t axis,
                                  const double *scales) {
    for (std::size_t o = 0; o < outer; ++o) {
        const std::int32_t *row = a + o * axis;
        float *target = out + o * axis;
        std::size_t j = 0;
        for (; j + 4 <= axis; j += 4) {
            const int32x4_t values = vld1q_s32(row + j);
            dequantize_store_f32_neon(target + j, vget_low_s32(values),
                                      vld1q_f64(scales + j));
            dequantize_store_f32_neon(target + j + 2,
                                      vget_high_s32(values),
                                      vld1q_f64(scales + j + 2));
        }
        for (; j < axis; ++j)
            target[j] = static_cast<float>(
                static_cast<double>(row[j]) * scales[j]);
    }
}

void dequantize_axis_i32_f64_neon(const std::int32_t *a, double *out,
                                  std::size_t outer, std::size_t axis,
                                  const double *scales) {
    for (std::size_t o = 0; o < outer; ++o) {
        const std::int32_t *row = a + o * axis;
        double *target = out + o * axis;
        std::size_t j = 0;
        for (; j + 4 <= axis; j += 4) {
            const int32x4_t values = vld1q_s32(row + j);
            dequantize_store_f64_neon(target + j, vget_low_s32(values),
                                      vld1q_f64(scales + j));
            dequantize_store_f64_neon(target + j + 2,
                                      vget_high_s32(values),
                                      vld1q_f64(scales + j + 2));
        }
        for (; j < axis; ++j)
            target[j] = static_cast<double>(row[j]) * scales[j];
    }
}

void scale_bias_i32_f32_neon(const std::int32_t *a, float *out,
                             std::size_t count, double scale, double bias,
                             bool has_bias) {
    const float64x2_t vscale = vdupq_n_f64(scale);
    const float64x2_t vbias = vdupq_n_f64(bias);
    std::size_t i = 0;
    for (; i + 2 <= count; i += 2) {
        float64x2_t value = dequantize_i32_pair_neon(vld1_s32(a + i), vscale);
        if (has_bias)
            value = vaddq_f64(value, vbias);
        vst1_f32(out + i, vcvt_f32_f64(value));
    }
    for (; i < count; ++i) {
        double value = static_cast<double>(a[i]) * scale;
        if (has_bias)
            value += bias;
        out[i] = static_cast<float>(value);
    }
}

void scale_bias_i32_f64_neon(const std::int32_t *a, double *out,
                             std::size_t count, double scale, double bias,
                             bool has_bias) {
    const float64x2_t vscale = vdupq_n_f64(scale);
    const float64x2_t vbias = vdupq_n_f64(bias);
    std::size_t i = 0;
    for (; i + 2 <= count; i += 2) {
        float64x2_t value = dequantize_i32_pair_neon(vld1_s32(a + i), vscale);
        if (has_bias)
            value = vaddq_f64(value, vbias);
        vst1q_f64(out + i, value);
    }
    for (; i < count; ++i) {
        double value = static_cast<double>(a[i]) * scale;
        if (has_bias)
            value += bias;
        out[i] = value;
    }
}

void scale_bias_i32_cols_f32_neon(const std::int32_t *a, float *out,
                                  std::size_t rows, std::size_t cols,
                                  const double *scales,
                                  const double *bias) {
    const bool has_bias = bias != nullptr;
    for (std::size_t i = 0; i < rows; ++i) {
        const std::int32_t *row = a + i * cols;
        float *target = out + i * cols;
        std::size_t j = 0;
        for (; j + 2 <= cols; j += 2) {
            float64x2_t value = dequantize_i32_pair_neon(
                vld1_s32(row + j), vld1q_f64(scales + j));
            if (has_bias)
                value = vaddq_f64(value, vld1q_f64(bias + j));
            vst1_f32(target + j, vcvt_f32_f64(value));
        }
        for (; j < cols; ++j) {
            double value = static_cast<double>(row[j]) * scales[j];
            if (has_bias)
                value += bias[j];
            target[j] = static_cast<float>(value);
        }
    }
}

void scale_bias_i32_cols_f64_neon(const std::int32_t *a, double *out,
                                  std::size_t rows, std::size_t cols,
                                  const double *scales,
                                  const double *bias) {
    const bool has_bias = bias != nullptr;
    for (std::size_t i = 0; i < rows; ++i) {
        const std::int32_t *row = a + i * cols;
        double *target = out + i * cols;
        std::size_t j = 0;
        for (; j + 2 <= cols; j += 2) {
            float64x2_t value = dequantize_i32_pair_neon(
                vld1_s32(row + j), vld1q_f64(scales + j));
            if (has_bias)
                value = vaddq_f64(value, vld1q_f64(bias + j));
            vst1q_f64(target + j, value);
        }
        for (; j < cols; ++j) {
            double value = static_cast<double>(row[j]) * scales[j];
            if (has_bias)
                value += bias[j];
            target[j] = value;
        }
    }
}

bool binary_i8_neon(const std::int8_t *a, const std::int8_t *b,
                    std::int8_t *out, std::size_t count, int op) {
    const int32x4_t minimum = vdupq_n_s32(-128);
    const int32x4_t maximum = vdupq_n_s32(127);
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8) {
        const int16x8_t left =
            vmovl_s8(vld1_s8(a + i));
        const int16x8_t right =
            vmovl_s8(vld1_s8(b + i));
        const int32x4_t left_low = vmovl_s16(vget_low_s16(left));
        const int32x4_t left_high = vmovl_s16(vget_high_s16(left));
        const int32x4_t right_low = vmovl_s16(vget_low_s16(right));
        const int32x4_t right_high = vmovl_s16(vget_high_s16(right));
        int32x4_t result_low;
        int32x4_t result_high;
        switch (static_cast<tensor_binary_kind>(op)) {
            case TENSOR_ADD:
                result_low = vaddq_s32(left_low, right_low);
                result_high = vaddq_s32(left_high, right_high);
                break;
            case TENSOR_SUB:
                result_low = vsubq_s32(left_low, right_low);
                result_high = vsubq_s32(left_high, right_high);
                break;
            case TENSOR_MUL:
                result_low = vmulq_s32(left_low, right_low);
                result_high = vmulq_s32(left_high, right_high);
                break;
            default:
                return false;
        }
        const uint32x4_t bad_low = vorrq_u32(
            vreinterpretq_u32_s32(vcgtq_s32(minimum, result_low)),
            vreinterpretq_u32_s32(vcgtq_s32(result_low, maximum)));
        const uint32x4_t bad_high = vorrq_u32(
            vreinterpretq_u32_s32(vcgtq_s32(minimum, result_high)),
            vreinterpretq_u32_s32(vcgtq_s32(result_high, maximum)));
        if (vmaxvq_u32(vorrq_u32(bad_low, bad_high)) != 0)
            return false;
        const int16x8_t combined = vcombine_s16(
            vmovn_s32(result_low), vmovn_s32(result_high));
        vst1_s8(out + i, vmovn_s16(combined));
    }
    return binary_integer_scalar(a + i, b + i, out + i, count - i, op,
                                 -128, 127);
}

bool binary_u8_neon(const std::uint8_t *a, const std::uint8_t *b,
                    std::uint8_t *out, std::size_t count, int op) {
    const int32x4_t minimum = vdupq_n_s32(0);
    const int32x4_t maximum = vdupq_n_s32(255);
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8) {
        const uint16x8_t left =
            vmovl_u8(vld1_u8(a + i));
        const uint16x8_t right =
            vmovl_u8(vld1_u8(b + i));
        const int32x4_t left_low =
            vreinterpretq_s32_u32(vmovl_u16(vget_low_u16(left)));
        const int32x4_t left_high =
            vreinterpretq_s32_u32(vmovl_u16(vget_high_u16(left)));
        const int32x4_t right_low =
            vreinterpretq_s32_u32(vmovl_u16(vget_low_u16(right)));
        const int32x4_t right_high =
            vreinterpretq_s32_u32(vmovl_u16(vget_high_u16(right)));
        int32x4_t result_low;
        int32x4_t result_high;
        switch (static_cast<tensor_binary_kind>(op)) {
            case TENSOR_ADD:
                result_low = vaddq_s32(left_low, right_low);
                result_high = vaddq_s32(left_high, right_high);
                break;
            case TENSOR_SUB:
                result_low = vsubq_s32(left_low, right_low);
                result_high = vsubq_s32(left_high, right_high);
                break;
            case TENSOR_MUL:
                result_low = vmulq_s32(left_low, right_low);
                result_high = vmulq_s32(left_high, right_high);
                break;
            default:
                return false;
        }
        const uint32x4_t bad_low = vorrq_u32(
            vreinterpretq_u32_s32(vcgtq_s32(minimum, result_low)),
            vreinterpretq_u32_s32(vcgtq_s32(result_low, maximum)));
        const uint32x4_t bad_high = vorrq_u32(
            vreinterpretq_u32_s32(vcgtq_s32(minimum, result_high)),
            vreinterpretq_u32_s32(vcgtq_s32(result_high, maximum)));
        if (vmaxvq_u32(vorrq_u32(bad_low, bad_high)) != 0)
            return false;
        const int16x8_t combined = vcombine_s16(
            vmovn_s32(result_low), vmovn_s32(result_high));
        vst1_u8(out + i, vreinterpret_u8_s8(vmovn_s16(combined)));
    }
    return binary_integer_scalar(a + i, b + i, out + i, count - i, op, 0, 255);
}

bool scale_i8_neon(const std::int8_t *a, std::int8_t *out,
                   std::size_t count, std::int64_t factor) {
    if (factor < -16777215 || factor > 16777215)
        return scale_integer_scalar(a, out, count, factor, -128, 127);
    const int32x4_t vfactor =
        vdupq_n_s32(static_cast<int>(factor));
    const int32x4_t minimum = vdupq_n_s32(-128);
    const int32x4_t maximum = vdupq_n_s32(127);
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8) {
        const int16x8_t values = vmovl_s8(vld1_s8(a + i));
        const int32x4_t low =
            vmulq_s32(vmovl_s16(vget_low_s16(values)), vfactor);
        const int32x4_t high =
            vmulq_s32(vmovl_s16(vget_high_s16(values)), vfactor);
        const uint32x4_t bad_low = vorrq_u32(
            vreinterpretq_u32_s32(vcgtq_s32(minimum, low)),
            vreinterpretq_u32_s32(vcgtq_s32(low, maximum)));
        const uint32x4_t bad_high = vorrq_u32(
            vreinterpretq_u32_s32(vcgtq_s32(minimum, high)),
            vreinterpretq_u32_s32(vcgtq_s32(high, maximum)));
        if (vmaxvq_u32(vorrq_u32(bad_low, bad_high)) != 0)
            return false;
        const int16x8_t combined =
            vcombine_s16(vmovn_s32(low), vmovn_s32(high));
        vst1_s8(out + i, vmovn_s16(combined));
    }
    return scale_integer_scalar(a + i, out + i, count - i, factor, -128,
                                127);
}

bool scale_u8_neon(const std::uint8_t *a, std::uint8_t *out,
                   std::size_t count, std::int64_t factor) {
    if (factor < -8421504 || factor > 8421504)
        return scale_integer_scalar(a, out, count, factor, 0, 255);
    const int32x4_t vfactor =
        vdupq_n_s32(static_cast<int>(factor));
    const int32x4_t minimum = vdupq_n_s32(0);
    const int32x4_t maximum = vdupq_n_s32(255);
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8) {
        const uint16x8_t values = vmovl_u8(vld1_u8(a + i));
        const int32x4_t low = vmulq_s32(
            vreinterpretq_s32_u32(vmovl_u16(vget_low_u16(values))),
            vfactor);
        const int32x4_t high = vmulq_s32(
            vreinterpretq_s32_u32(vmovl_u16(vget_high_u16(values))),
            vfactor);
        const uint32x4_t bad_low = vorrq_u32(
            vreinterpretq_u32_s32(vcgtq_s32(minimum, low)),
            vreinterpretq_u32_s32(vcgtq_s32(low, maximum)));
        const uint32x4_t bad_high = vorrq_u32(
            vreinterpretq_u32_s32(vcgtq_s32(minimum, high)),
            vreinterpretq_u32_s32(vcgtq_s32(high, maximum)));
        if (vmaxvq_u32(vorrq_u32(bad_low, bad_high)) != 0)
            return false;
        const int16x8_t combined =
            vcombine_s16(vmovn_s32(low), vmovn_s32(high));
        vst1_u8(out + i, vreinterpret_u8_s8(vmovn_s16(combined)));
    }
    return scale_integer_scalar(a + i, out + i, count - i, factor, 0, 255);
}

#endif // SKI_TENSOR_NEON

void matmul_u8_scalar(const std::uint8_t *a, const std::uint8_t *b,
                      std::int32_t *out, std::size_t m, std::size_t k,
                      std::size_t n) {
    for (std::size_t i = 0; i < m; ++i) {
        for (std::size_t j = 0; j < n; ++j) {
            std::int32_t sum = 0;
            for (std::size_t p = 0; p < k; ++p)
                sum += static_cast<std::int32_t>(a[i * k + p]) *
                       static_cast<std::int32_t>(b[p * n + j]);
            out[i * n + j] = sum;
        }
    }
}

template <typename T>
std::uint64_t sum_unsigned_scalar(const T *a, std::size_t count) {
    std::uint64_t total = 0;
    for (std::size_t i = 0; i < count; ++i)
        total += a[i];
    return total;
}

template <typename T>
std::uint64_t min_unsigned_scalar(const T *a, std::size_t count) {
    if (count == 0)
        return 0;
    T best = a[0];
    for (std::size_t i = 1; i < count; ++i)
        if (a[i] < best)
            best = a[i];
    return best;
}

template <typename T>
std::uint64_t max_unsigned_scalar(const T *a, std::size_t count) {
    if (count == 0)
        return 0;
    T best = a[0];
    for (std::size_t i = 1; i < count; ++i)
        if (a[i] > best)
            best = a[i];
    return best;
}

void matmul_i8_scalar(const std::int8_t *a, const std::int8_t *b,
                      std::int32_t *out, std::size_t m, std::size_t k,
                      std::size_t n) {
    for (std::size_t i = 0; i < m; ++i) {
        for (std::size_t j = 0; j < n; ++j) {
            std::int32_t sum = 0;
            for (std::size_t p = 0; p < k; ++p)
                sum += static_cast<std::int32_t>(a[i * k + p]) *
                       static_cast<std::int32_t>(b[p * n + j]);
            out[i * n + j] = sum;
        }
    }
}

template <typename DstT, bool ColumnScale>
void matmul_i8_scaled_scalar(const std::int8_t *a, const std::int8_t *b,
                             DstT *out, std::size_t m, std::size_t k,
                             std::size_t n, const double *scales,
                             const double *bias, bool has_bias) {
    for (std::size_t i = 0; i < m; ++i) {
        double row_scale = 0.0;
        double row_bias = 0.0;
        if constexpr (!ColumnScale) {
            row_scale = scales[i];
            if (has_bias)
                row_bias = bias[i];
        }
        for (std::size_t j = 0; j < n; ++j) {
            std::int32_t sum = 0;
            for (std::size_t p = 0; p < k; ++p)
                sum += static_cast<std::int32_t>(a[i * k + p]) *
                       static_cast<std::int32_t>(b[p * n + j]);
            double scale = row_scale;
            double offset = row_bias;
            if constexpr (ColumnScale) {
                scale = scales[j];
                if (has_bias)
                    offset = bias[j];
            }
            double value = static_cast<double>(sum) * scale;
            if (has_bias)
                value += offset;
            out[i * n + j] = static_cast<DstT>(value);
        }
    }
}

template <typename DstT>
void depthwise_conv_i8_scaled_scalar(
    const std::int8_t *x, const std::int8_t *weight, DstT *out,
    std::size_t batches, std::size_t channels, std::size_t height,
    std::size_t width, std::size_t kernel_h, std::size_t kernel_w,
    std::size_t padding, std::size_t dilation, std::size_t out_h,
    std::size_t out_w, const double *scales, const double *bias) {
    const bool has_bias = bias != nullptr;
    const std::size_t kernel_flat = kernel_h * kernel_w;
    for (std::size_t n = 0; n < batches; ++n) {
        for (std::size_t c = 0; c < channels; ++c) {
            const std::int8_t *plane =
                x + (n * channels + c) * height * width;
            const std::int8_t *weights = weight + c * kernel_flat;
            const double scale = scales[c];
            const double bias_value = has_bias ? bias[c] : 0.0;
            for (std::size_t oh = 0; oh < out_h; ++oh) {
                DstT *out_row =
                    out + ((n * channels + c) * out_h + oh) * out_w;
                for (std::size_t ow = 0; ow < out_w; ++ow) {
                    depthwise_i8_scaled_pixel(
                        plane, weights, height, width, kernel_h, kernel_w,
                        padding, dilation, oh, ow, out_row + ow, scale,
                        bias_value, has_bias);
                }
            }
        }
    }
}

bool matmul_i16_scalar(const std::int16_t *a, const std::int16_t *b,
                       std::int16_t *out, std::size_t m, std::size_t k,
                       std::size_t n) {
    for (std::size_t i = 0; i < m; ++i) {
        for (std::size_t j = 0; j < n; ++j) {
            std::int64_t sum = 0;
            for (std::size_t p = 0; p < k; ++p) {
                std::int64_t product = 0;
                if (!checked_mul_i64_simd(a[i * k + p], b[p * n + j],
                                          &product) ||
                    !checked_add_i64_simd(sum, product, &sum))
                    return false;
            }
            if (sum < -32768 || sum > 32767)
                return false;
            out[i * n + j] = static_cast<std::int16_t>(sum);
        }
    }
    return true;
}

template <typename T>
std::int64_t sum_signed_scalar(const T *a, std::size_t count) {
    std::int64_t total = 0;
    for (std::size_t i = 0; i < count; ++i)
        total += a[i];
    return total;
}

template <typename T>
std::int64_t min_signed_scalar(const T *a, std::size_t count) {
    std::int64_t best = a[0];
    for (std::size_t i = 1; i < count; ++i)
        best = std::min(best, static_cast<std::int64_t>(a[i]));
    return best;
}

template <typename T>
std::int64_t max_signed_scalar(const T *a, std::size_t count) {
    std::int64_t best = a[0];
    for (std::size_t i = 1; i < count; ++i)
        best = std::max(best, static_cast<std::int64_t>(a[i]));
    return best;
}

template <typename T>
T dot_scalar(const T *a, const T *b, std::size_t count) {
    T total = 0;
    for (std::size_t i = 0; i < count; ++i)
        total += a[i] * b[i];
    return total;
}

template <typename T>
void axpy_scalar(const T *a, T factor, T *out, std::size_t count) {
    for (std::size_t i = 0; i < count; ++i)
        out[i] += factor * a[i];
}

/* One attention row with the online-softmax formulation: a running max and
 * sum over key blocks, rescaling the value accumulator instead of storing
 * the whole score row. */
template <typename T>
void attention_row_scalar(const T *q_row, const T *k, const T *v,
                          const double *mask_row, const double *bias_row,
                          T *out_row, std::size_t sk, std::size_t dim,
                          std::size_t v_dim, T scale, bool causal,
                          std::int64_t causal_offset, std::size_t qi,
                          T *scores, T *accumulator) {
    const T neg_inf = -std::numeric_limits<T>::infinity();
    for (std::size_t t = 0; t < sk; ++t) {
        const bool blocked =
            (causal && static_cast<std::int64_t>(t) >
                            causal_offset + static_cast<std::int64_t>(qi)) ||
            (mask_row && mask_row[t] <= 0.0);
        T score = blocked ? neg_inf
                          : dot_scalar(q_row, k + t * dim, dim) * scale;
        if (!blocked && bias_row)
            score += static_cast<T>(bias_row[t]);
        scores[t] = score;
    }
    T running_max = neg_inf;
    T running_sum = 0;
    std::fill(accumulator, accumulator + v_dim, static_cast<T>(0));
    constexpr std::size_t kBlock = 64;
    for (std::size_t start = 0; start < sk; start += kBlock) {
        const std::size_t stop = std::min(sk, start + kBlock);
        T block_max = neg_inf;
        for (std::size_t t = start; t < stop; ++t)
            block_max = std::max(block_max, scores[t]);
        const T new_max = std::max(running_max, block_max);
        const T alpha = std::exp(running_max - new_max);
        running_sum *= alpha;
        for (std::size_t d = 0; d < v_dim; ++d)
            accumulator[d] *= alpha;
        for (std::size_t t = start; t < stop; ++t) {
            const T weight = std::exp(scores[t] - new_max);
            running_sum += weight;
            axpy_scalar(v + t * v_dim, weight, accumulator, v_dim);
        }
        running_max = new_max;
    }
    const T inverse = static_cast<T>(1) / running_sum;
    for (std::size_t d = 0; d < v_dim; ++d)
        out_row[d] = accumulator[d] * inverse;
}

template <typename T>
void lerp_scalar(T *dst, const T *other, std::size_t count,
                 T self_factor, T other_factor) {
    for (std::size_t i = 0; i < count; ++i)
        dst[i] = dst[i] * self_factor + other[i] * other_factor;
}

template <typename T>
double sum_squares_scalar(const T *a, std::size_t count) {
    double total = 0.0;
    for (std::size_t i = 0; i < count; ++i) {
        const double value = static_cast<double>(a[i]);
        total += value * value;
    }
    return total;
}

bool matmul_i32_scalar(const std::int32_t *a, const std::int32_t *b,
                       std::int32_t *out, std::size_t m, std::size_t k,
                       std::size_t n) {
    for (std::size_t i = 0; i < m; ++i) {
        for (std::size_t j = 0; j < n; ++j) {
            std::int64_t sum = 0;
            for (std::size_t p = 0; p < k; ++p) {
                std::int64_t product = 0;
                if (!checked_mul_i64_simd(a[i * k + p], b[p * n + j],
                                          &product) ||
                    !checked_add_i64_simd(sum, product, &sum))
                    return false;
            }
            if (sum < std::numeric_limits<std::int32_t>::min() ||
                sum > std::numeric_limits<std::int32_t>::max())
                return false;
            out[i * n + j] = static_cast<std::int32_t>(sum);
        }
    }
    return true;
}

void matmul_f16_scalar(const std::uint16_t *a, const std::uint16_t *b,
                       std::uint16_t *out, std::size_t m, std::size_t k,
                       std::size_t n) {
    std::vector<float> row(k, 0.0f);
    for (std::size_t i = 0; i < m; ++i) {
        for (std::size_t p = 0; p < k; ++p)
            row[p] = tensor_half_to_float(a[i * k + p]);
        for (std::size_t j = 0; j < n; ++j) {
            float sum = 0.0f;
            for (std::size_t p = 0; p < k; ++p)
                sum = std::fma(row[p], tensor_half_to_float(b[p * n + j]),
                               sum);
            out[i * n + j] = tensor_float_to_half(sum);
        }
    }
}

void matmul_bf16_scalar(const std::uint16_t *a, const std::uint16_t *b,
                        std::uint16_t *out, std::size_t m, std::size_t k,
                        std::size_t n) {
    std::vector<float> row(k, 0.0f);
    for (std::size_t i = 0; i < m; ++i) {
        for (std::size_t p = 0; p < k; ++p)
            row[p] = tensor_bf16_to_float(a[i * k + p]);
        for (std::size_t j = 0; j < n; ++j) {
            float sum = 0.0f;
            for (std::size_t p = 0; p < k; ++p)
                sum = std::fma(row[p], tensor_bf16_to_float(b[p * n + j]),
                               sum);
            out[i * n + j] = tensor_float_to_bf16(sum);
        }
    }
}

float apply_binary_scalar(float left, float right, int op) {
    switch (op) {
        case TENSOR_ADD: return left + right;
        case TENSOR_SUB: return left - right;
        case TENSOR_MUL: return left * right;
        case TENSOR_DIV: return left / right;
    }
    return left;
}

void binary_f16_scalar(const std::uint16_t *a, const std::uint16_t *b,
                       std::uint16_t *out, std::size_t count, int op) {
    for (std::size_t i = 0; i < count; ++i)
        out[i] = tensor_float_to_half(apply_binary_scalar(
            tensor_half_to_float(a[i]), tensor_half_to_float(b[i]), op));
}

void binary_bf16_scalar(const std::uint16_t *a, const std::uint16_t *b,
                        std::uint16_t *out, std::size_t count, int op) {
    for (std::size_t i = 0; i < count; ++i)
        out[i] = tensor_float_to_bf16(apply_binary_scalar(
            tensor_bf16_to_float(a[i]), tensor_bf16_to_float(b[i]), op));
}

void scale_f16_scalar(const std::uint16_t *a, float factor,
                      std::uint16_t *out, std::size_t count) {
    for (std::size_t i = 0; i < count; ++i)
        out[i] = tensor_float_to_half(tensor_half_to_float(a[i]) * factor);
}

void scale_bf16_scalar(const std::uint16_t *a, float factor,
                       std::uint16_t *out, std::size_t count) {
    for (std::size_t i = 0; i < count; ++i)
        out[i] = tensor_float_to_bf16(tensor_bf16_to_float(a[i]) * factor);
}

double sum_f16_scalar(const std::uint16_t *a, std::size_t count) {
    double sum = 0.0;
    for (std::size_t i = 0; i < count; ++i)
        sum += static_cast<double>(tensor_half_to_float(a[i]));
    return sum;
}

double sum_bf16_scalar(const std::uint16_t *a, std::size_t count) {
    double sum = 0.0;
    for (std::size_t i = 0; i < count; ++i)
        sum += static_cast<double>(tensor_bf16_to_float(a[i]));
    return sum;
}

double min_f16_scalar(const std::uint16_t *a, std::size_t count) {
    if (count == 0)
        return 0.0;
    double result = static_cast<double>(tensor_half_to_float(a[0]));
    for (std::size_t i = 1; i < count; ++i)
        result = std::fmin(
            result, static_cast<double>(tensor_half_to_float(a[i])));
    return result;
}

double max_f16_scalar(const std::uint16_t *a, std::size_t count) {
    if (count == 0)
        return 0.0;
    double result = static_cast<double>(tensor_half_to_float(a[0]));
    for (std::size_t i = 1; i < count; ++i)
        result = std::fmax(
            result, static_cast<double>(tensor_half_to_float(a[i])));
    return result;
}

double min_bf16_scalar(const std::uint16_t *a, std::size_t count) {
    if (count == 0)
        return 0.0;
    double result = static_cast<double>(tensor_bf16_to_float(a[0]));
    for (std::size_t i = 1; i < count; ++i)
        result = std::fmin(
            result, static_cast<double>(tensor_bf16_to_float(a[i])));
    return result;
}

double max_bf16_scalar(const std::uint16_t *a, std::size_t count) {
    if (count == 0)
        return 0.0;
    double result = static_cast<double>(tensor_bf16_to_float(a[0]));
    for (std::size_t i = 1; i < count; ++i)
        result = std::fmax(
            result, static_cast<double>(tensor_bf16_to_float(a[i])));
    return result;
}

template <typename T>
double max_abs_scalar(const T *a, std::size_t count) {
    double maximum = 0.0;
    for (std::size_t i = 0; i < count; ++i) {
        const double magnitude = std::fabs(static_cast<double>(a[i]));
        if (magnitude > maximum)
            maximum = magnitude;
    }
    return maximum;
}

template <typename T>
void max_abs_axis_scalar(const T *a, std::size_t outer, std::size_t axis,
                         double *max_out) {
    for (std::size_t j = 0; j < axis; ++j) {
        double maximum = 0.0;
        for (std::size_t o = 0; o < outer; ++o) {
            const double magnitude =
                std::fabs(static_cast<double>(a[o * axis + j]));
            if (magnitude > maximum)
                maximum = magnitude;
        }
        max_out[j] = maximum;
    }
}

inline std::int8_t encode_i8_scalar(double value, double scale, int qmax) {
    long long code = static_cast<long long>(std::llround(value / scale));
    if (code > qmax)
        code = qmax;
    if (code < -qmax)
        code = -qmax;
    return static_cast<std::int8_t>(code);
}

template <typename T>
void quantize_i8_scalar(const T *a, std::int8_t *out, std::size_t count,
                        double scale, int qmax) {
    for (std::size_t i = 0; i < count; ++i)
        out[i] = encode_i8_scalar(static_cast<double>(a[i]), scale, qmax);
}

template <typename T>
void quantize_i8_axis_scalar(const T *a, std::int8_t *out,
                             std::size_t outer, std::size_t axis,
                             const double *scales, int qmax) {
    for (std::size_t o = 0; o < outer; ++o) {
        const T *row = a + o * axis;
        std::int8_t *target = out + o * axis;
        for (std::size_t j = 0; j < axis; ++j)
            target[j] = encode_i8_scalar(static_cast<double>(row[j]),
                                         scales[j], qmax);
    }
}

template <typename SrcT, typename DstT>
void dequantize_scalar(const SrcT *a, DstT *out, std::size_t count,
                       double scale) {
    for (std::size_t i = 0; i < count; ++i) {
        const double value = static_cast<double>(a[i]) * scale;
        out[i] = static_cast<DstT>(value);
    }
}

template <typename SrcT, typename DstT>
void dequantize_axis_scalar(const SrcT *a, DstT *out, std::size_t outer,
                            std::size_t axis, const double *scales) {
    for (std::size_t o = 0; o < outer; ++o) {
        const SrcT *row = a + o * axis;
        DstT *target = out + o * axis;
        for (std::size_t j = 0; j < axis; ++j) {
            const double value = static_cast<double>(row[j]) * scales[j];
            target[j] = static_cast<DstT>(value);
        }
    }
}

template <typename DstT>
void scale_bias_i32_scalar(const std::int32_t *a, DstT *out,
                           std::size_t count, double scale, double bias,
                           bool has_bias) {
    for (std::size_t i = 0; i < count; ++i) {
        double value = static_cast<double>(a[i]) * scale;
        if (has_bias)
            value += bias;
        out[i] = static_cast<DstT>(value);
    }
}

template <typename DstT>
void scale_bias_i32_cols_scalar(const std::int32_t *a, DstT *out,
                                std::size_t rows, std::size_t cols,
                                const double *scales, const double *bias) {
    const bool has_bias = bias != nullptr;
    for (std::size_t i = 0; i < rows; ++i) {
        const std::int32_t *row = a + i * cols;
        DstT *target = out + i * cols;
        for (std::size_t j = 0; j < cols; ++j) {
            double value = static_cast<double>(row[j]) * scales[j];
            if (has_bias)
                value += bias[j];
            target[j] = static_cast<DstT>(value);
        }
    }
}

void jacobi_dots_f64_scalar(const double *x, const double *y,
                            std::size_t count, double *xx, double *yy,
                            double *xy) {
    double dot_xx = 0.0;
    double dot_yy = 0.0;
    double dot_xy = 0.0;
    for (std::size_t i = 0; i < count; ++i) {
        dot_xx += x[i] * x[i];
        dot_yy += y[i] * y[i];
        dot_xy += x[i] * y[i];
    }
    *xx = dot_xx;
    *yy = dot_yy;
    *xy = dot_xy;
}

void jacobi_rotate_f64_scalar(double *x, double *y, std::size_t count,
                              double c, double s) {
    for (std::size_t i = 0; i < count; ++i) {
        const double vx = x[i];
        const double vy = y[i];
        x[i] = c * vx - s * vy;
        y[i] = s * vx + c * vy;
    }
}

template <typename T>
void binary_complex_scalar(const T *a, const T *b, T *out,
                           std::size_t count, tensor_binary_kind op) {
    for (std::size_t i = 0; i < count; ++i) {
        const double ar = static_cast<double>(a[2 * i]);
        const double ai = static_cast<double>(a[2 * i + 1]);
        const double br = static_cast<double>(b[2 * i]);
        const double bi = static_cast<double>(b[2 * i + 1]);
        double rr = 0.0;
        double ri = 0.0;
        switch (op) {
            case TENSOR_ADD:
                rr = ar + br;
                ri = ai + bi;
                break;
            case TENSOR_SUB:
                rr = ar - br;
                ri = ai - bi;
                break;
            case TENSOR_MUL:
                rr = ar * br - ai * bi;
                ri = ar * bi + ai * br;
                break;
            case TENSOR_DIV: {
                const double denominator = br * br + bi * bi;
                if (denominator != 0.0) {
                    rr = (ar * br + ai * bi) / denominator;
                    ri = (ai * br - ar * bi) / denominator;
                }
                break;
            }
        }
        out[2 * i] = static_cast<T>(rr);
        out[2 * i + 1] = static_cast<T>(ri);
    }
}

template <typename T>
void matmul_complex_scalar(const T *a, const T *b, T *out,
                           std::size_t m, std::size_t k, std::size_t n) {
    std::vector<double> row_re(n, 0.0);
    std::vector<double> row_im(n, 0.0);
    for (std::size_t i = 0; i < m; ++i) {
        std::fill(row_re.begin(), row_re.end(), 0.0);
        std::fill(row_im.begin(), row_im.end(), 0.0);
        const T *left = a + 2 * i * k;
        for (std::size_t p = 0; p < k; ++p) {
            const double left_re = static_cast<double>(left[2 * p]);
            const double left_im = static_cast<double>(left[2 * p + 1]);
            const T *right = b + 2 * p * n;
            for (std::size_t j = 0; j < n; ++j) {
                const double right_re =
                    static_cast<double>(right[2 * j]);
                const double right_im =
                    static_cast<double>(right[2 * j + 1]);
                row_re[j] += left_re * right_re - left_im * right_im;
                row_im[j] += left_re * right_im + left_im * right_re;
            }
        }
        T *target = out + 2 * i * n;
        for (std::size_t j = 0; j < n; ++j) {
            target[2 * j] = static_cast<T>(row_re[j]);
            target[2 * j + 1] = static_cast<T>(row_im[j]);
        }
    }
}

template <typename T>
void conj_complex_scalar(const T *a, T *out, std::size_t count) {
    for (std::size_t i = 0; i < count; ++i) {
        out[2 * i] = a[2 * i];
        out[2 * i + 1] = -a[2 * i + 1];
    }
}

template <typename T>
bool any_zero_denom_scalar(const T *b, std::size_t count) {
    for (std::size_t i = 0; i < count; ++i) {
        const double re = static_cast<double>(b[2 * i]);
        const double im = static_cast<double>(b[2 * i + 1]);
        if (re * re + im * im == 0.0)
            return true;
    }
    return false;
}

template <typename T>
void from_parts_scalar(const T *real, const T *imag, T *out,
                       std::size_t count) {
    for (std::size_t i = 0; i < count; ++i) {
        out[2 * i] = real[i];
        out[2 * i + 1] = imag[i];
    }
}

template <typename T>
void real_part_scalar(const T *a, T *out, std::size_t count) {
    for (std::size_t i = 0; i < count; ++i)
        out[i] = a[2 * i];
}

template <typename T>
void imag_part_scalar(const T *a, T *out, std::size_t count) {
    for (std::size_t i = 0; i < count; ++i)
        out[i] = a[2 * i + 1];
}

} // namespace

bool tensor_simd_avx2_enabled() {
#if SKI_TENSOR_AVX2
    const char *level = std::getenv("SKI_SIMD_LEVEL");
    if (level && std::strcmp(level, "scalar") == 0)
        return false;
    if (level && std::strcmp(level, "avx2") == 0)
        return avx2_available();
    return avx2_available();
#elif SKI_TENSOR_NEON
    const char *level = std::getenv("SKI_SIMD_LEVEL");
    if (level && std::strcmp(level, "scalar") == 0)
        return false;
    return true;
#else
    return false;
#endif
}

namespace {

#if SKI_TENSOR_AVX2
bool simd_kernels_available() { return tensor_simd_avx2_enabled(); }
bool simd_f16_available() {
    return tensor_simd_avx2_enabled() && f16c_available();
}
bool simd_f16_fma_available() {
    return tensor_simd_avx2_enabled() && f16c_available() && fma_available();
}
bool simd_fma_available() {
    return tensor_simd_avx2_enabled() && fma_available();
}
#elif SKI_TENSOR_NEON
bool simd_kernels_available() { return tensor_simd_avx2_enabled(); }
bool simd_f16_available() { return tensor_simd_avx2_enabled(); }
bool simd_f16_fma_available() { return tensor_simd_avx2_enabled(); }
bool simd_fma_available() { return tensor_simd_avx2_enabled(); }
#else
bool simd_kernels_available() { return false; }
bool simd_f16_available() { return false; }
bool simd_f16_fma_available() { return false; }
bool simd_fma_available() { return false; }
#endif

} // namespace

namespace {

/* Row blocks for a parallel matmul (1 = run single-threaded). */
std::size_t matmul_blocks(std::size_t m, std::size_t k, std::size_t n) {
    if (!ski::tensor_parallel::matmul_worth_parallelizing(m, k, n))
        return 1;
    const std::size_t threads =
        static_cast<std::size_t>(ski::tensor_parallel::threads());
    return std::min(threads, m);
}

/* Split a flat element range into blocks; each element is written by exactly
 * one block, so results are identical to the sequential loop. */
std::size_t flat_blocks(std::size_t count) {
    constexpr std::size_t kMinElementsPerBlock = 1u << 16;
    if (count < 2 * kMinElementsPerBlock)
        return 1;
    const std::size_t threads =
        static_cast<std::size_t>(ski::tensor_parallel::threads());
    if (threads <= 1)
        return 1;
    return std::min(threads, count / kMinElementsPerBlock);
}

template <typename Run>
void run_flat(std::size_t count, Run &&run) {
    const std::size_t blocks = flat_blocks(count);
    if (blocks <= 1) {
        run(std::size_t(0), count);
        return;
    }
    const std::size_t chunk = (count + blocks - 1) / blocks;
    ski::tensor_parallel::parallel_for_blocks(
        blocks, [&](std::size_t block) {
            const std::size_t begin = block * chunk;
            if (begin >= count)
                return;
            run(begin, std::min(chunk, count - begin));
        });
}

} // namespace

void tensor_simd_add_f32(const float *a, const float *b, float *out,
                         std::size_t count) {
    run_flat(count, [&](std::size_t begin, std::size_t length) {
#if SKI_TENSOR_SIMD
        if (simd_kernels_available()) {
            add_f32(a + begin, b + begin, out + begin, length);
            return;
        }
#endif
        tensor_kernel_binary_f32(a + begin, b + begin, out + begin, length,
                                 TENSOR_ADD);
    });
}
void tensor_simd_add_f64(const double *a, const double *b, double *out,
                         std::size_t count) {
    run_flat(count, [&](std::size_t begin, std::size_t length) {
#if SKI_TENSOR_SIMD
        if (simd_kernels_available()) {
            add_f64(a + begin, b + begin, out + begin, length);
            return;
        }
#endif
        tensor_kernel_binary_f64(a + begin, b + begin, out + begin, length,
                                 TENSOR_ADD);
    });
}
void tensor_simd_sub_f32(const float *a, const float *b, float *out,
                         std::size_t count) {
    run_flat(count, [&](std::size_t begin, std::size_t length) {
#if SKI_TENSOR_SIMD
        if (simd_kernels_available()) {
            sub_f32(a + begin, b + begin, out + begin, length);
            return;
        }
#endif
        tensor_kernel_binary_f32(a + begin, b + begin, out + begin, length,
                                 TENSOR_SUB);
    });
}
void tensor_simd_sub_f64(const double *a, const double *b, double *out,
                         std::size_t count) {
    run_flat(count, [&](std::size_t begin, std::size_t length) {
#if SKI_TENSOR_SIMD
        if (simd_kernels_available()) {
            sub_f64(a + begin, b + begin, out + begin, length);
            return;
        }
#endif
        tensor_kernel_binary_f64(a + begin, b + begin, out + begin, length,
                                 TENSOR_SUB);
    });
}
void tensor_simd_mul_f32(const float *a, const float *b, float *out,
                         std::size_t count) {
    run_flat(count, [&](std::size_t begin, std::size_t length) {
#if SKI_TENSOR_SIMD
        if (simd_kernels_available()) {
            mul_f32(a + begin, b + begin, out + begin, length);
            return;
        }
#endif
        tensor_kernel_binary_f32(a + begin, b + begin, out + begin, length,
                                 TENSOR_MUL);
    });
}
void tensor_simd_mul_f64(const double *a, const double *b, double *out,
                         std::size_t count) {
    run_flat(count, [&](std::size_t begin, std::size_t length) {
#if SKI_TENSOR_SIMD
        if (simd_kernels_available()) {
            mul_f64(a + begin, b + begin, out + begin, length);
            return;
        }
#endif
        tensor_kernel_binary_f64(a + begin, b + begin, out + begin, length,
                                 TENSOR_MUL);
    });
}
void tensor_simd_div_f32(const float *a, const float *b, float *out,
                         std::size_t count) {
    run_flat(count, [&](std::size_t begin, std::size_t length) {
#if SKI_TENSOR_SIMD
        if (simd_kernels_available()) {
            div_f32(a + begin, b + begin, out + begin, length);
            return;
        }
#endif
        tensor_kernel_binary_f32(a + begin, b + begin, out + begin, length,
                                 TENSOR_DIV);
    });
}
void tensor_simd_div_f64(const double *a, const double *b, double *out,
                         std::size_t count) {
    run_flat(count, [&](std::size_t begin, std::size_t length) {
#if SKI_TENSOR_SIMD
        if (simd_kernels_available()) {
            div_f64(a + begin, b + begin, out + begin, length);
            return;
        }
#endif
        tensor_kernel_binary_f64(a + begin, b + begin, out + begin, length,
                                 TENSOR_DIV);
    });
}
void tensor_simd_scale_f32(const float *a, float factor, float *out,
                           std::size_t count) {
    run_flat(count, [&](std::size_t begin, std::size_t length) {
#if SKI_TENSOR_SIMD
        if (simd_kernels_available()) {
            scale_f32(a + begin, factor, out + begin, length);
            return;
        }
#endif
        tensor_kernel_scale_f32(a + begin, factor, out + begin, length);
    });
}
void tensor_simd_scale_f64(const double *a, double factor, double *out,
                           std::size_t count) {
    run_flat(count, [&](std::size_t begin, std::size_t length) {
#if SKI_TENSOR_SIMD
        if (simd_kernels_available()) {
            scale_f64(a + begin, factor, out + begin, length);
            return;
        }
#endif
        tensor_kernel_scale_f64(a + begin, factor, out + begin, length);
    });
}

void tensor_simd_unary_f32(const float *a, float *out, std::size_t count,
                           int op) {
    run_flat(count, [&](std::size_t begin, std::size_t length) {
#if SKI_TENSOR_SIMD
        if (simd_kernels_available()) {
            unary_f32(a + begin, out + begin, length, op);
            return;
        }
#endif
        unary_scalar(a + begin, out + begin, length, op);
    });
}

void tensor_simd_unary_f64(const double *a, double *out, std::size_t count,
                           int op) {
    run_flat(count, [&](std::size_t begin, std::size_t length) {
#if SKI_TENSOR_SIMD
        if (simd_kernels_available()) {
            unary_f64(a + begin, out + begin, length, op);
            return;
        }
#endif
        unary_scalar(a + begin, out + begin, length, op);
    });
}

void tensor_simd_exp_f32(const float *a, float *out, std::size_t count) {
    run_flat(count, [&](std::size_t begin, std::size_t length) {
#if SKI_TENSOR_SIMD
        if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2 || SKI_TENSOR_NEON
            exp_f32(a + begin, out + begin, length);
            return;
#endif
        }
#endif
        for (std::size_t i = 0; i < length; ++i)
            out[begin + i] = std::exp(a[begin + i]);
    });
}

void tensor_simd_log_f32(const float *a, float *out, std::size_t count) {
    run_flat(count, [&](std::size_t begin, std::size_t length) {
#if SKI_TENSOR_SIMD
        if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2 || SKI_TENSOR_NEON
            log_f32(a + begin, out + begin, length);
            return;
#endif
        }
#endif
        for (std::size_t i = 0; i < length; ++i)
            out[begin + i] = std::log(a[begin + i]);
    });
}

void tensor_simd_exp_f64(const double *a, double *out, std::size_t count) {
    run_flat(count, [&](std::size_t begin, std::size_t length) {
#if SKI_TENSOR_SIMD
        if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2 || SKI_TENSOR_NEON
            exp_f64(a + begin, out + begin, length);
            return;
#endif
        }
#endif
        for (std::size_t i = 0; i < length; ++i)
            out[begin + i] = std::exp(a[begin + i]);
    });
}

void tensor_simd_log_f64(const double *a, double *out, std::size_t count) {
    run_flat(count, [&](std::size_t begin, std::size_t length) {
#if SKI_TENSOR_SIMD
        if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2 || SKI_TENSOR_NEON
            log_f64(a + begin, out + begin, length);
            return;
#endif
        }
#endif
        for (std::size_t i = 0; i < length; ++i)
            out[begin + i] = std::log(a[begin + i]);
    });
}

void tensor_simd_tanh_f32(const float *a, float *out,
                              std::size_t count) {
    run_flat(count, [&](std::size_t begin, std::size_t length) {
#if SKI_TENSOR_SIMD
        if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2 || SKI_TENSOR_NEON
            tanh_f32(a + begin, out + begin, length);
            return;
#endif
        }
#endif
        for (std::size_t i = 0; i < length; ++i)
            out[begin + i] = std::tanh(a[begin + i]);
    });
}

void tensor_simd_tanh_f64(const double *a, double *out,
                              std::size_t count) {
    run_flat(count, [&](std::size_t begin, std::size_t length) {
#if SKI_TENSOR_SIMD
        if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2 || SKI_TENSOR_NEON
            tanh_f64(a + begin, out + begin, length);
            return;
#endif
        }
#endif
        for (std::size_t i = 0; i < length; ++i)
            out[begin + i] = std::tanh(a[begin + i]);
    });
}

void tensor_simd_sin_f32(const float *a, float *out,
                              std::size_t count) {
    run_flat(count, [&](std::size_t begin, std::size_t length) {
#if SKI_TENSOR_SIMD
        if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2 || SKI_TENSOR_NEON
            sin_f32(a + begin, out + begin, length);
            return;
#endif
        }
#endif
        for (std::size_t i = 0; i < length; ++i)
            out[begin + i] = std::sin(a[begin + i]);
    });
}

void tensor_simd_sin_f64(const double *a, double *out,
                              std::size_t count) {
    run_flat(count, [&](std::size_t begin, std::size_t length) {
#if SKI_TENSOR_SIMD
        if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2 || SKI_TENSOR_NEON
            sin_f64(a + begin, out + begin, length);
            return;
#endif
        }
#endif
        for (std::size_t i = 0; i < length; ++i)
            out[begin + i] = std::sin(a[begin + i]);
    });
}

void tensor_simd_cos_f32(const float *a, float *out,
                              std::size_t count) {
    run_flat(count, [&](std::size_t begin, std::size_t length) {
#if SKI_TENSOR_SIMD
        if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2 || SKI_TENSOR_NEON
            cos_f32(a + begin, out + begin, length);
            return;
#endif
        }
#endif
        for (std::size_t i = 0; i < length; ++i)
            out[begin + i] = std::cos(a[begin + i]);
    });
}

void tensor_simd_cos_f64(const double *a, double *out,
                              std::size_t count) {
    run_flat(count, [&](std::size_t begin, std::size_t length) {
#if SKI_TENSOR_SIMD
        if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2 || SKI_TENSOR_NEON
            cos_f64(a + begin, out + begin, length);
            return;
#endif
        }
#endif
        for (std::size_t i = 0; i < length; ++i)
            out[begin + i] = std::cos(a[begin + i]);
    });
}

void tensor_simd_clamp_f32(const float *a, float *out, std::size_t count,
                           bool has_min, float min_value, bool has_max,
                           float max_value) {
    run_flat(count, [&](std::size_t begin, std::size_t length) {
#if SKI_TENSOR_SIMD
        if (simd_kernels_available()) {
            clamp_f32(a + begin, out + begin, length, has_min, min_value,
                      has_max, max_value);
            return;
        }
#endif
        clamp_scalar(a + begin, out + begin, length, has_min, min_value,
                     has_max, max_value);
    });
}

void tensor_simd_clamp_f64(const double *a, double *out, std::size_t count,
                           bool has_min, double min_value, bool has_max,
                           double max_value) {
    run_flat(count, [&](std::size_t begin, std::size_t length) {
#if SKI_TENSOR_SIMD
        if (simd_kernels_available()) {
            clamp_f64(a + begin, out + begin, length, has_min, min_value,
                      has_max, max_value);
            return;
        }
#endif
        clamp_scalar(a + begin, out + begin, length, has_min, min_value,
                     has_max, max_value);
    });
}

void tensor_simd_math_unary_f32(const float *a, float *out,
                                std::size_t count, int op) {
    run_flat(count, [&](std::size_t begin, std::size_t length) {
#if SKI_TENSOR_SIMD
        if (simd_kernels_available()) {
            math_unary_f32(a + begin, out + begin, length, op);
            return;
        }
#endif
        math_unary_scalar(a + begin, out + begin, length, op);
    });
}

void tensor_simd_math_unary_f64(const double *a, double *out,
                                std::size_t count, int op) {
    run_flat(count, [&](std::size_t begin, std::size_t length) {
#if SKI_TENSOR_SIMD
        if (simd_kernels_available()) {
            math_unary_f64(a + begin, out + begin, length, op);
            return;
        }
#endif
        math_unary_scalar(a + begin, out + begin, length, op);
    });
}

void tensor_simd_math_binary_f32(const float *a, const float *b, float *out,
                                 std::size_t count, int op) {
    run_flat(count, [&](std::size_t begin, std::size_t length) {
#if SKI_TENSOR_SIMD
        if (simd_kernels_available()) {
            math_binary_f32(a + begin, b + begin, out + begin, length, op);
            return;
        }
#endif
        math_binary_scalar(a + begin, b + begin, out + begin, length, op);
    });
}

void tensor_simd_math_binary_f64(const double *a, const double *b,
                                 double *out, std::size_t count, int op) {
    run_flat(count, [&](std::size_t begin, std::size_t length) {
#if SKI_TENSOR_SIMD
        if (simd_kernels_available()) {
            math_binary_f64(a + begin, b + begin, out + begin, length, op);
            return;
        }
#endif
        math_binary_scalar(a + begin, b + begin, out + begin, length, op);
    });
}

void tensor_simd_compare_f32(const float *a, const float *b,
                             unsigned char *out, std::size_t count, int op) {
    run_flat(count, [&](std::size_t begin, std::size_t length) {
#if SKI_TENSOR_SIMD
        if (simd_kernels_available()) {
            compare_f32(a + begin, b + begin, out + begin, length, op);
            return;
        }
#endif
        compare_scalar(a + begin, b + begin, out + begin, length, op);
    });
}

void tensor_simd_compare_f64(const double *a, const double *b,
                             unsigned char *out, std::size_t count, int op) {
    run_flat(count, [&](std::size_t begin, std::size_t length) {
#if SKI_TENSOR_SIMD
        if (simd_kernels_available()) {
            compare_f64(a + begin, b + begin, out + begin, length, op);
            return;
        }
#endif
        compare_scalar(a + begin, b + begin, out + begin, length, op);
    });
}

void tensor_simd_logical_binary_f32(const float *a, const float *b,
                                    unsigned char *out, std::size_t count,
                                    int op) {
    run_flat(count, [&](std::size_t begin, std::size_t length) {
#if SKI_TENSOR_SIMD
        if (simd_kernels_available()) {
            logical_binary_f32(a + begin, b + begin, out + begin, length, op);
            return;
        }
#endif
        logical_binary_scalar(a + begin, b + begin, out + begin, length, op);
    });
}

void tensor_simd_logical_binary_f64(const double *a, const double *b,
                                    unsigned char *out, std::size_t count,
                                    int op) {
    run_flat(count, [&](std::size_t begin, std::size_t length) {
#if SKI_TENSOR_SIMD
        if (simd_kernels_available()) {
            logical_binary_f64(a + begin, b + begin, out + begin, length, op);
            return;
        }
#endif
        logical_binary_scalar(a + begin, b + begin, out + begin, length, op);
    });
}

void tensor_simd_logical_binary_u8(const std::uint8_t *a,
                                   const std::uint8_t *b,
                                   unsigned char *out, std::size_t count,
                                   int op) {
    run_flat(count, [&](std::size_t begin, std::size_t length) {
#if SKI_TENSOR_SIMD
        if (simd_kernels_available()) {
            logical_binary_u8(a + begin, b + begin, out + begin, length, op);
            return;
        }
#endif
        logical_binary_scalar(a + begin, b + begin, out + begin, length, op);
    });
}

void tensor_simd_logical_not_f32(const float *a, unsigned char *out,
                                 std::size_t count) {
    run_flat(count, [&](std::size_t begin, std::size_t length) {
#if SKI_TENSOR_SIMD
        if (simd_kernels_available()) {
            logical_not_f32(a + begin, out + begin, length);
            return;
        }
#endif
        logical_not_scalar(a + begin, out + begin, length);
    });
}

void tensor_simd_logical_not_f64(const double *a, unsigned char *out,
                                 std::size_t count) {
    run_flat(count, [&](std::size_t begin, std::size_t length) {
#if SKI_TENSOR_SIMD
        if (simd_kernels_available()) {
            logical_not_f64(a + begin, out + begin, length);
            return;
        }
#endif
        logical_not_scalar(a + begin, out + begin, length);
    });
}

void tensor_simd_logical_not_u8(const std::uint8_t *a, unsigned char *out,
                                std::size_t count) {
    run_flat(count, [&](std::size_t begin, std::size_t length) {
#if SKI_TENSOR_SIMD
        if (simd_kernels_available()) {
            logical_not_u8(a + begin, out + begin, length);
            return;
        }
#endif
        logical_not_scalar(a + begin, out + begin, length);
    });
}

void tensor_simd_fp_check_f32(const float *a, unsigned char *out,
                              std::size_t count, int op) {
    run_flat(count, [&](std::size_t begin, std::size_t length) {
#if SKI_TENSOR_SIMD
        if (simd_kernels_available()) {
            fp_check_f32(a + begin, out + begin, length, op);
            return;
        }
#endif
        fp_check_scalar(a + begin, out + begin, length, op);
    });
}

void tensor_simd_fp_check_f64(const double *a, unsigned char *out,
                              std::size_t count, int op) {
    run_flat(count, [&](std::size_t begin, std::size_t length) {
#if SKI_TENSOR_SIMD
        if (simd_kernels_available()) {
            fp_check_f64(a + begin, out + begin, length, op);
            return;
        }
#endif
        fp_check_scalar(a + begin, out + begin, length, op);
    });
}

std::uint64_t tensor_simd_count_nonzero_f32(const float *a,
                                            std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available())
        return count_nonzero_f32(a, count);
#endif
    return count_nonzero_scalar(a, count);
}

std::uint64_t tensor_simd_count_nonzero_f64(const double *a,
                                            std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available())
        return count_nonzero_f64(a, count);
#endif
    return count_nonzero_scalar(a, count);
}

std::uint64_t tensor_simd_count_nonzero_u8(const std::uint8_t *a,
                                           std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available())
        return count_nonzero_u8(a, count);
#endif
    return count_nonzero_scalar(a, count);
}

void tensor_simd_count_nonzero_axis_f32(const float *a,
                                        std::uint64_t *counts,
                                        std::size_t outer,
                                        std::size_t axis,
                                        std::size_t inner) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
        count_nonzero_axis_f32(a, counts, outer, axis, inner);
        return;
    }
#endif
    count_axis_scalar(a, counts, outer, axis, inner);
}

void tensor_simd_count_nonzero_axis_f64(const double *a,
                                        std::uint64_t *counts,
                                        std::size_t outer,
                                        std::size_t axis,
                                        std::size_t inner) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
        count_nonzero_axis_f64(a, counts, outer, axis, inner);
        return;
    }
#endif
    count_axis_scalar(a, counts, outer, axis, inner);
}

double tensor_simd_sum_f32(const float *a, std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available())
        return sum_f32(a, count);
#endif
    return tensor_kernel_sum_f32(a, count);
}
double tensor_simd_sum_f64(const double *a, std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available())
        return sum_f64(a, count);
#endif
    return tensor_kernel_sum_f64(a, count);
}
double tensor_simd_min_f32(const float *a, std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available())
        return min_f32(a, count);
#endif
    return tensor_kernel_min_f32(a, count);
}
double tensor_simd_min_f64(const double *a, std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available())
        return min_f64(a, count);
#endif
    return tensor_kernel_min_f64(a, count);
}
double tensor_simd_max_f32(const float *a, std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available())
        return max_f32(a, count);
#endif
    return tensor_kernel_max_f32(a, count);
}
double tensor_simd_max_f64(const double *a, std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available())
        return max_f64(a, count);
#endif
    return tensor_kernel_max_f64(a, count);
}
void tensor_simd_matmul_f32(const float *a, const float *b, float *out,
                            std::size_t m, std::size_t k, std::size_t n) {
    auto run_rows = [&](std::size_t begin, std::size_t rows) {
#if SKI_TENSOR_SIMD
        if (simd_kernels_available()) {
            matmul_f32(a + begin * k, b, out + begin * n, rows, k, n);
            return;
        }
#endif
        tensor_kernel_matmul_f32(a + begin * k, b, out + begin * n, rows, k,
                                 n);
    };
    const std::size_t blocks = matmul_blocks(m, k, n);
    if (blocks <= 1) {
        run_rows(0, m);
        return;
    }
    const std::size_t rows = (m + blocks - 1) / blocks;
    ski::tensor_parallel::parallel_for_blocks(
        blocks, [&](std::size_t block) {
            const std::size_t begin = block * rows;
            if (begin >= m)
                return;
            run_rows(begin, std::min(rows, m - begin));
        });
}
void tensor_simd_matmul_f64(const double *a, const double *b, double *out,
                            std::size_t m, std::size_t k, std::size_t n) {
    auto run_rows = [&](std::size_t begin, std::size_t rows) {
#if SKI_TENSOR_SIMD
        if (simd_kernels_available()) {
            matmul_f64(a + begin * k, b, out + begin * n, rows, k, n);
            return;
        }
#endif
        tensor_kernel_matmul_f64(a + begin * k, b, out + begin * n, rows, k,
                                 n);
    };
    const std::size_t blocks = matmul_blocks(m, k, n);
    if (blocks <= 1) {
        run_rows(0, m);
        return;
    }
    const std::size_t rows = (m + blocks - 1) / blocks;
    ski::tensor_parallel::parallel_for_blocks(
        blocks, [&](std::size_t block) {
            const std::size_t begin = block * rows;
            if (begin >= m)
                return;
            run_rows(begin, std::min(rows, m - begin));
        });
}


std::uint64_t tensor_simd_sum_u8(const std::uint8_t *a, std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available())
        return sum_u8(a, count);
#endif
    return sum_unsigned_scalar(a, count);
}
std::uint64_t tensor_simd_sum_u16(const std::uint16_t *a, std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available())
        return sum_u16(a, count);
#endif
    return sum_unsigned_scalar(a, count);
}
std::uint64_t tensor_simd_sum_u32(const std::uint32_t *a, std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available())
        return sum_u32(a, count);
#endif
    return sum_unsigned_scalar(a, count);
}
std::uint64_t tensor_simd_min_u8(const std::uint8_t *a, std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available())
        return min_u8(a, count);
#endif
    return min_unsigned_scalar(a, count);
}
std::uint64_t tensor_simd_min_u16(const std::uint16_t *a, std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available())
        return min_u16(a, count);
#endif
    return min_unsigned_scalar(a, count);
}
std::uint64_t tensor_simd_min_u32(const std::uint32_t *a, std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available())
        return min_u32(a, count);
#endif
    return min_unsigned_scalar(a, count);
}
std::uint64_t tensor_simd_max_u8(const std::uint8_t *a, std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available())
        return max_u8(a, count);
#endif
    return max_unsigned_scalar(a, count);
}
std::uint64_t tensor_simd_max_u16(const std::uint16_t *a, std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available())
        return max_u16(a, count);
#endif
    return max_unsigned_scalar(a, count);
}
std::uint64_t tensor_simd_max_u32(const std::uint32_t *a, std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available())
        return max_u32(a, count);
#endif
    return max_unsigned_scalar(a, count);
}

void tensor_simd_matmul_u8(const std::uint8_t *a, const std::uint8_t *b,
                           std::int32_t *out, std::size_t m, std::size_t k,
                           std::size_t n) {
    auto run_rows = [&](std::size_t begin, std::size_t rows) {
#if SKI_TENSOR_SIMD
        if (simd_kernels_available()) {
            matmul_u8(a + begin * k, b, out + begin * n, rows, k, n);
            return;
        }
#endif
        matmul_u8_scalar(a + begin * k, b, out + begin * n, rows, k, n);
    };
    const std::size_t blocks = matmul_blocks(m, k, n);
    if (blocks <= 1) {
        run_rows(0, m);
        return;
    }
    const std::size_t rows = (m + blocks - 1) / blocks;
    ski::tensor_parallel::parallel_for_blocks(
        blocks, [&](std::size_t block) {
            const std::size_t begin = block * rows;
            if (begin >= m)
                return;
            run_rows(begin, std::min(rows, m - begin));
        });
}

void tensor_simd_matmul_i8(const std::int8_t *a, const std::int8_t *b,
                           std::int32_t *out, std::size_t m, std::size_t k,
                           std::size_t n) {
    auto run_rows = [&](std::size_t begin, std::size_t rows) {
#if SKI_TENSOR_SIMD
        if (simd_kernels_available()) {
            matmul_i8(a + begin * k, b, out + begin * n, rows, k, n);
            return;
        }
#endif
        matmul_i8_scalar(a + begin * k, b, out + begin * n, rows, k, n);
    };
    const std::size_t blocks = matmul_blocks(m, k, n);
    if (blocks <= 1) {
        run_rows(0, m);
        return;
    }
    const std::size_t rows = (m + blocks - 1) / blocks;
    ski::tensor_parallel::parallel_for_blocks(
        blocks, [&](std::size_t block) {
            const std::size_t begin = block * rows;
            if (begin >= m)
                return;
            run_rows(begin, std::min(rows, m - begin));
        });
}

void tensor_simd_matmul_i8_scaled_f32(
    const std::int8_t *a, const std::int8_t *b, float *out, std::size_t m,
    std::size_t k, std::size_t n, const double *scales, const double *bias,
    bool column_scale) {
    const bool has_bias = bias != nullptr;
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        if (column_scale)
            matmul_i8_scaled_avx2<float, true>(
                a, b, out, m, k, n, scales, bias, has_bias);
        else
            matmul_i8_scaled_avx2<float, false>(
                a, b, out, m, k, n, scales, bias, has_bias);
        return;
#elif SKI_TENSOR_NEON
        if (column_scale)
            matmul_i8_scaled_neon<float, true>(
                a, b, out, m, k, n, scales, bias, has_bias);
        else
            matmul_i8_scaled_neon<float, false>(
                a, b, out, m, k, n, scales, bias, has_bias);
        return;
#endif
    }
#endif
    if (column_scale)
        matmul_i8_scaled_scalar<float, true>(
            a, b, out, m, k, n, scales, bias, has_bias);
    else
        matmul_i8_scaled_scalar<float, false>(
            a, b, out, m, k, n, scales, bias, has_bias);
}

void tensor_simd_matmul_i8_scaled_f64(
    const std::int8_t *a, const std::int8_t *b, double *out, std::size_t m,
    std::size_t k, std::size_t n, const double *scales, const double *bias,
    bool column_scale) {
    const bool has_bias = bias != nullptr;
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        if (column_scale)
            matmul_i8_scaled_avx2<double, true>(
                a, b, out, m, k, n, scales, bias, has_bias);
        else
            matmul_i8_scaled_avx2<double, false>(
                a, b, out, m, k, n, scales, bias, has_bias);
        return;
#elif SKI_TENSOR_NEON
        if (column_scale)
            matmul_i8_scaled_neon<double, true>(
                a, b, out, m, k, n, scales, bias, has_bias);
        else
            matmul_i8_scaled_neon<double, false>(
                a, b, out, m, k, n, scales, bias, has_bias);
        return;
#endif
    }
#endif
    if (column_scale)
        matmul_i8_scaled_scalar<double, true>(
            a, b, out, m, k, n, scales, bias, has_bias);
    else
        matmul_i8_scaled_scalar<double, false>(
            a, b, out, m, k, n, scales, bias, has_bias);
}

void tensor_simd_depthwise_conv_i8_scaled_f32(
    const std::int8_t *x, const std::int8_t *weight, float *out,
    std::size_t batches, std::size_t channels, std::size_t height,
    std::size_t width, std::size_t kernel_h, std::size_t kernel_w,
    std::size_t padding, std::size_t dilation, std::size_t out_h,
    std::size_t out_w, const double *scales, const double *bias) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        depthwise_conv_i8_scaled_avx2<float>(
            x, weight, out, batches, channels, height, width, kernel_h,
            kernel_w, padding, dilation, out_h, out_w, scales, bias);
        return;
#elif SKI_TENSOR_NEON
        depthwise_conv_i8_scaled_neon<float>(
            x, weight, out, batches, channels, height, width, kernel_h,
            kernel_w, padding, dilation, out_h, out_w, scales, bias);
        return;
#endif
    }
#endif
    depthwise_conv_i8_scaled_scalar<float>(
        x, weight, out, batches, channels, height, width, kernel_h,
        kernel_w, padding, dilation, out_h, out_w, scales, bias);
}

void tensor_simd_depthwise_conv_i8_scaled_f64(
    const std::int8_t *x, const std::int8_t *weight, double *out,
    std::size_t batches, std::size_t channels, std::size_t height,
    std::size_t width, std::size_t kernel_h, std::size_t kernel_w,
    std::size_t padding, std::size_t dilation, std::size_t out_h,
    std::size_t out_w, const double *scales, const double *bias) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        depthwise_conv_i8_scaled_avx2<double>(
            x, weight, out, batches, channels, height, width, kernel_h,
            kernel_w, padding, dilation, out_h, out_w, scales, bias);
        return;
#elif SKI_TENSOR_NEON
        depthwise_conv_i8_scaled_neon<double>(
            x, weight, out, batches, channels, height, width, kernel_h,
            kernel_w, padding, dilation, out_h, out_w, scales, bias);
        return;
#endif
    }
#endif
    depthwise_conv_i8_scaled_scalar<double>(
        x, weight, out, batches, channels, height, width, kernel_h,
        kernel_w, padding, dilation, out_h, out_w, scales, bias);
}

bool tensor_simd_binary_i8(const std::int8_t *a, const std::int8_t *b,
                           std::int8_t *out, std::size_t count, int op) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        return binary_i8_avx2(a, b, out, count, op);
#elif SKI_TENSOR_NEON
        return binary_i8_neon(a, b, out, count, op);
#endif
    }
#endif
    return binary_integer_scalar(a, b, out, count, op, -128, 127);
}

bool tensor_simd_binary_u8(const std::uint8_t *a, const std::uint8_t *b,
                           std::uint8_t *out, std::size_t count, int op) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        return binary_u8_avx2(a, b, out, count, op);
#elif SKI_TENSOR_NEON
        return binary_u8_neon(a, b, out, count, op);
#endif
    }
#endif
    return binary_integer_scalar(a, b, out, count, op, 0, 255);
}

bool tensor_simd_scale_i8(const std::int8_t *a, std::int8_t *out,
                          std::size_t count, std::int64_t factor) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        return scale_i8_avx2(a, out, count, factor);
#elif SKI_TENSOR_NEON
        return scale_i8_neon(a, out, count, factor);
#endif
    }
#endif
    return scale_integer_scalar(a, out, count, factor, -128, 127);
}

bool tensor_simd_scale_u8(const std::uint8_t *a, std::uint8_t *out,
                          std::size_t count, std::int64_t factor) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        return scale_u8_avx2(a, out, count, factor);
#elif SKI_TENSOR_NEON
        return scale_u8_neon(a, out, count, factor);
#endif
    }
#endif
    return scale_integer_scalar(a, out, count, factor, 0, 255);
}

bool tensor_simd_matmul_i16(const std::int16_t *a, const std::int16_t *b,
                           std::int16_t *out, std::size_t m, std::size_t k,
                           std::size_t n) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        const std::size_t blocks = matmul_blocks(m, k, n);
        if (blocks > 1) {
            std::atomic<bool> overflow{false};
            const std::size_t rows = (m + blocks - 1) / blocks;
            ski::tensor_parallel::parallel_for_blocks(
                blocks, [&](std::size_t block) {
                    if (overflow.load(std::memory_order_relaxed))
                        return;
                    const std::size_t begin = block * rows;
                    if (begin >= m)
                        return;
                    if (!matmul_i16(a + begin * k, b, out + begin * n,
                                    std::min(rows, m - begin), k, n))
                        overflow.store(true);
                });
            return !overflow.load();
        }
        return matmul_i16(a, b, out, m, k, n);
#endif
    }
#endif
    return matmul_i16_scalar(a, b, out, m, k, n);
}

std::int64_t tensor_simd_sum_i8(
    const std::int8_t *a, std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        return sum_signed_avx2(a, count);
#endif
    }
#endif
    return sum_signed_scalar(a, count);
}

std::int64_t tensor_simd_sum_i16(
    const std::int16_t *a, std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        return sum_signed_avx2(a, count);
#endif
    }
#endif
    return sum_signed_scalar(a, count);
}

std::int64_t tensor_simd_sum_i32(
    const std::int32_t *a, std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        return sum_signed_avx2(a, count);
#endif
    }
#endif
    return sum_signed_scalar(a, count);
}

std::int64_t tensor_simd_min_i8(
    const std::int8_t *a, std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        return min_signed_avx2(a, count);
#endif
    }
#endif
    return min_signed_scalar(a, count);
}

std::int64_t tensor_simd_min_i16(
    const std::int16_t *a, std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        return min_signed_avx2(a, count);
#endif
    }
#endif
    return min_signed_scalar(a, count);
}

std::int64_t tensor_simd_min_i32(
    const std::int32_t *a, std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        return min_signed_avx2(a, count);
#endif
    }
#endif
    return min_signed_scalar(a, count);
}

std::int64_t tensor_simd_max_i8(
    const std::int8_t *a, std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        return max_signed_avx2(a, count);
#endif
    }
#endif
    return max_signed_scalar(a, count);
}

std::int64_t tensor_simd_max_i16(
    const std::int16_t *a, std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        return max_signed_avx2(a, count);
#endif
    }
#endif
    return max_signed_scalar(a, count);
}

std::int64_t tensor_simd_max_i32(
    const std::int32_t *a, std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        return max_signed_avx2(a, count);
#endif
    }
#endif
    return max_signed_scalar(a, count);
}

void tensor_simd_lerp_f32(float *dst, const float *other,
                               float self_factor,
                               float other_factor,
                               std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2 || SKI_TENSOR_NEON
        lerp_f32(dst, other, self_factor, other_factor, count);
        return;
#endif
    }
#endif
    lerp_scalar(dst, other, count, self_factor, other_factor);
}

void tensor_simd_lerp_f64(double *dst, const double *other,
                               double self_factor,
                               double other_factor,
                               std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2 || SKI_TENSOR_NEON
        lerp_f64(dst, other, self_factor, other_factor, count);
        return;
#endif
    }
#endif
    lerp_scalar(dst, other, count, self_factor, other_factor);
}

void tensor_simd_mul_add_f32(
    const float *a, const float *b, const float *c, float *out,
    std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_fma_available()) {
#if SKI_TENSOR_AVX2
        mul_add_f32_fma(a, b, c, out, count);
#elif SKI_TENSOR_NEON
        mul_add_f32(a, b, c, out, count);
#endif
        return;
    }
#endif
    for (std::size_t i = 0; i < count; ++i)
        out[i] = a[i] * b[i] + c[i];
}

void tensor_simd_scale_add_f32(
    const float *a, float factor, float addend, float *out,
    std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_fma_available()) {
#if SKI_TENSOR_AVX2
        scale_add_f32_fma(a, factor, addend, out, count);
#elif SKI_TENSOR_NEON
        scale_add_f32(a, factor, addend, out, count);
#endif
        return;
    }
#endif
    for (std::size_t i = 0; i < count; ++i)
        out[i] = a[i] * factor + addend;
}

void tensor_simd_mul_add_f64(
    const double *a, const double *b, const double *c, double *out,
    std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_fma_available()) {
#if SKI_TENSOR_AVX2
        mul_add_f64_fma(a, b, c, out, count);
#elif SKI_TENSOR_NEON
        mul_add_f64(a, b, c, out, count);
#endif
        return;
    }
#endif
    for (std::size_t i = 0; i < count; ++i)
        out[i] = a[i] * b[i] + c[i];
}

void tensor_simd_scale_add_f64(
    const double *a, double factor, double addend, double *out,
    std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_fma_available()) {
#if SKI_TENSOR_AVX2
        scale_add_f64_fma(a, factor, addend, out, count);
#elif SKI_TENSOR_NEON
        scale_add_f64(a, factor, addend, out, count);
#endif
        return;
    }
#endif
    for (std::size_t i = 0; i < count; ++i)
        out[i] = a[i] * factor + addend;
}

/* Applies bias (optional) and relu (activation == 1) to the matmul output.
 * Other dtypes or non-AVX2 builds fall back to matmul + a post pass. */
void tensor_simd_matmul_f32_epilogue(const float *a, const float *b,
                                    float *out, std::size_t m, std::size_t k,
                                    std::size_t n, const float *bias,
                                    int activation) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        const std::size_t blocks = matmul_blocks(m, k, n);
        if (blocks <= 1) {
            matmul_f32_epilogue(a, b, out, m, k, n, bias, activation);
            return;
        }
        const std::size_t rows = (m + blocks - 1) / blocks;
        ski::tensor_parallel::parallel_for_blocks(
            blocks, [&](std::size_t block) {
                const std::size_t begin = block * rows;
                if (begin >= m)
                    return;
                const std::size_t count = std::min(rows, m - begin);
                matmul_f32_epilogue(a + begin * k, b, out + begin * n, count,
                                    k, n, bias, activation);
            });
        return;
#endif
    }
#endif
    tensor_kernel_matmul_f32(a, b, out, m, k, n);
    for (std::size_t i = 0; i < m; ++i) {
        for (std::size_t j = 0; j < n; ++j) {
            float value = out[i * n + j];
            if (bias)
                value += bias[j];
            if (activation == 1 && value < 0.0f)
                value = 0.0f;
            out[i * n + j] = value;
        }
    }
}

void tensor_simd_matmul_f64_epilogue(const double *a, const double *b,
                                    double *out, std::size_t m, std::size_t k,
                                    std::size_t n, const double *bias,
                                    int activation) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        const std::size_t blocks = matmul_blocks(m, k, n);
        if (blocks <= 1) {
            matmul_f64_epilogue(a, b, out, m, k, n, bias, activation);
            return;
        }
        const std::size_t rows = (m + blocks - 1) / blocks;
        ski::tensor_parallel::parallel_for_blocks(
            blocks, [&](std::size_t block) {
                const std::size_t begin = block * rows;
                if (begin >= m)
                    return;
                const std::size_t count = std::min(rows, m - begin);
                matmul_f64_epilogue(a + begin * k, b, out + begin * n, count,
                                    k, n, bias, activation);
            });
        return;
#endif
    }
#endif
    tensor_kernel_matmul_f64(a, b, out, m, k, n);
    for (std::size_t i = 0; i < m; ++i) {
        for (std::size_t j = 0; j < n; ++j) {
            double value = out[i * n + j];
            if (bias)
                value += bias[j];
            if (activation == 1 && value < 0.0)
                value = 0.0;
            out[i * n + j] = value;
        }
    }
}

double tensor_simd_sum_squares_f32(
    const float *a, std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available())
        return sum_squares_f32(a, count);
#endif
    return sum_squares_scalar(a, count);
}

double tensor_simd_sum_squares_f64(
    const double *a, std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available())
        return sum_squares_f64(a, count);
#endif
    return sum_squares_scalar(a, count);
}


#if SKI_TENSOR_AVX2 || SKI_TENSOR_NEON
template <typename T, typename Kernel>
void attention_backward_rows(
    Kernel &&batch_fn, const T *q, const T *k, const T *v, const T *output,
    const T *grad_output, const double *mask, const double *bias, T *dq,
    T *dk, T *dv, std::size_t batches, std::size_t q_len, std::size_t k_len,
    std::size_t dim, std::size_t v_dim, T scale, bool causal,
    std::int64_t causal_offset) {
    auto run_batch = [&](std::size_t begin, std::size_t count) {
        std::vector<T> scores(k_len);
        std::vector<T> deltas(k_len);
        for (std::size_t batch = begin; batch < begin + count; ++batch) {
            batch_fn(q + batch * q_len * dim, k + batch * k_len * dim,
                     v + batch * k_len * v_dim,
                     output + batch * q_len * v_dim,
                     grad_output + batch * q_len * v_dim, mask, bias,
                     dq + batch * q_len * dim, dk + batch * k_len * dim,
                     dv + batch * k_len * v_dim, q_len, k_len, dim, v_dim,
                     scale, causal, causal_offset, scores.data(),
                     deltas.data());
        }
    };
    const std::size_t blocks = matmul_blocks(batches, q_len, k_len * dim);
    if (blocks <= 1) {
        run_batch(0, batches);
        return;
    }
    const std::size_t chunk = (batches + blocks - 1) / blocks;
    ski::tensor_parallel::parallel_for_blocks(
        blocks, [&](std::size_t block) {
            const std::size_t begin = block * chunk;
            if (begin >= batches)
                return;
            run_batch(begin, std::min(chunk, batches - begin));
        });
}
#endif

void tensor_simd_attention_backward_f32(
    const float *q, const float *k, const float *v, const float *output,
    const float *grad_output, const double *mask, const double *bias,
    float *dq, float *dk, float *dv, std::size_t batches, std::size_t q_len,
    std::size_t k_len, std::size_t dim, std::size_t v_dim, float scale,
    bool causal, std::int64_t causal_offset) {
#if SKI_TENSOR_AVX2 || SKI_TENSOR_NEON
    attention_backward_rows<float>(
        attention_backward_batch_f32, q, k, v, output, grad_output, mask,
        bias, dq, dk, dv, batches, q_len, k_len, dim, v_dim, scale, causal,
        causal_offset);
#endif
}

void tensor_simd_attention_backward_f64(
    const double *q, const double *k, const double *v, const double *output,
    const double *grad_output, const double *mask, const double *bias,
    double *dq, double *dk, double *dv, std::size_t batches, std::size_t q_len,
    std::size_t k_len, std::size_t dim, std::size_t v_dim, double scale,
    bool causal, std::int64_t causal_offset) {
#if SKI_TENSOR_AVX2 || SKI_TENSOR_NEON
    attention_backward_rows<double>(
        attention_backward_batch_f64, q, k, v, output, grad_output, mask,
        bias, dq, dk, dv, batches, q_len, k_len, dim, v_dim, scale, causal,
        causal_offset);
#endif
}

void tensor_simd_attention_f32(
    const float *q, const float *k, const float *v,
    const double *mask, const double *bias, float *out,
    std::size_t batches, std::size_t sq, std::size_t sk,
    std::size_t dim, std::size_t v_dim, float scale, bool causal,
    std::int64_t causal_offset) {
    const std::size_t rows = batches * sq;
    auto run_rows = [&](std::size_t begin, std::size_t count) {
        std::vector<float> scores(sk);
        std::vector<float> accumulator(v_dim);
        for (std::size_t row = begin; row < begin + count; ++row) {
            const std::size_t batch = row / sq;
            const std::size_t qi = row % sq;
            const double *mask_row = mask ? mask + qi * sk : nullptr;
            const double *bias_row = bias ? bias + qi * sk : nullptr;
#if SKI_TENSOR_SIMD
            if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2 || SKI_TENSOR_NEON
                attention_row_f32(
                    q + row * dim, k + batch * sk * dim,
                    v + batch * sk * v_dim, mask_row, bias_row,
                    out + row * v_dim, sk, dim, v_dim, scale,
                    causal, causal_offset, qi, scores.data(),
                    accumulator.data());
                continue;
#endif
            }
#endif
            attention_row_scalar(
                q + row * dim, k + batch * sk * dim,
                v + batch * sk * v_dim, mask_row, bias_row,
                out + row * v_dim, sk, dim, v_dim, scale, causal,
                causal_offset, qi, scores.data(), accumulator.data());
        }
    };
    const std::size_t blocks = matmul_blocks(rows, sk, dim);
    if (blocks <= 1) {
        run_rows(0, rows);
        return;
    }
    const std::size_t chunk = (rows + blocks - 1) / blocks;
    ski::tensor_parallel::parallel_for_blocks(
        blocks, [&](std::size_t block) {
            const std::size_t begin = block * chunk;
            if (begin >= rows)
                return;
            run_rows(begin, std::min(chunk, rows - begin));
        });
}

void tensor_simd_attention_f64(
    const double *q, const double *k, const double *v,
    const double *mask, const double *bias, double *out,
    std::size_t batches, std::size_t sq, std::size_t sk,
    std::size_t dim, std::size_t v_dim, double scale, bool causal,
    std::int64_t causal_offset) {
    const std::size_t rows = batches * sq;
    auto run_rows = [&](std::size_t begin, std::size_t count) {
        std::vector<double> scores(sk);
        std::vector<double> accumulator(v_dim);
        for (std::size_t row = begin; row < begin + count; ++row) {
            const std::size_t batch = row / sq;
            const std::size_t qi = row % sq;
            const double *mask_row = mask ? mask + qi * sk : nullptr;
            const double *bias_row = bias ? bias + qi * sk : nullptr;
#if SKI_TENSOR_SIMD
            if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2 || SKI_TENSOR_NEON
                attention_row_f64(
                    q + row * dim, k + batch * sk * dim,
                    v + batch * sk * v_dim, mask_row, bias_row,
                    out + row * v_dim, sk, dim, v_dim, scale,
                    causal, causal_offset, qi, scores.data(),
                    accumulator.data());
                continue;
#endif
            }
#endif
            attention_row_scalar(
                q + row * dim, k + batch * sk * dim,
                v + batch * sk * v_dim, mask_row, bias_row,
                out + row * v_dim, sk, dim, v_dim, scale, causal,
                causal_offset, qi, scores.data(), accumulator.data());
        }
    };
    const std::size_t blocks = matmul_blocks(rows, sk, dim);
    if (blocks <= 1) {
        run_rows(0, rows);
        return;
    }
    const std::size_t chunk = (rows + blocks - 1) / blocks;
    ski::tensor_parallel::parallel_for_blocks(
        blocks, [&](std::size_t block) {
            const std::size_t begin = block * chunk;
            if (begin >= rows)
                return;
            run_rows(begin, std::min(chunk, rows - begin));
        });
}

bool tensor_simd_matmul_i32(const std::int32_t *a, const std::int32_t *b,
                            std::int32_t *out, std::size_t m, std::size_t k,
                            std::size_t n) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2 || SKI_TENSOR_NEON
        const std::size_t blocks = matmul_blocks(m, k, n);
        if (blocks > 1) {
            std::atomic<bool> overflow{false};
            const std::size_t rows = (m + blocks - 1) / blocks;
            ski::tensor_parallel::parallel_for_blocks(
                blocks, [&](std::size_t block) {
                    if (overflow.load(std::memory_order_relaxed))
                        return;
                    const std::size_t begin = block * rows;
                    if (begin >= m)
                        return;
                    if (!matmul_i32(a + begin * k, b, out + begin * n,
                                    std::min(rows, m - begin), k, n))
                        overflow.store(true);
                });
            return !overflow.load();
        }
        return matmul_i32(a, b, out, m, k, n);
#endif
    }
#endif
    return matmul_i32_scalar(a, b, out, m, k, n);
}

void tensor_simd_matmul_f16(const std::uint16_t *a, const std::uint16_t *b,
                            std::uint16_t *out, std::size_t m, std::size_t k,
                            std::size_t n) {
#if SKI_TENSOR_SIMD
    if (simd_f16_fma_available()) {
        matmul_f16(a, b, out, m, k, n);
        return;
    }
#endif
    matmul_f16_scalar(a, b, out, m, k, n);
}

void tensor_simd_matmul_bf16(const std::uint16_t *a,
                             const std::uint16_t *b, std::uint16_t *out,
                             std::size_t m, std::size_t k, std::size_t n) {
#if SKI_TENSOR_SIMD
    if (simd_fma_available()) {
        matmul_bf16(a, b, out, m, k, n);
        return;
    }
#endif
    matmul_bf16_scalar(a, b, out, m, k, n);
}

void tensor_simd_binary_f16(const std::uint16_t *a, const std::uint16_t *b,
                            std::uint16_t *out, std::size_t count, int op) {
#if SKI_TENSOR_SIMD
    if (simd_f16_available()) {
        binary_f16(a, b, out, count, op);
        return;
    }
#endif
    binary_f16_scalar(a, b, out, count, op);
}

void tensor_simd_binary_bf16(const std::uint16_t *a, const std::uint16_t *b,
                             std::uint16_t *out, std::size_t count, int op) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
        binary_bf16(a, b, out, count, op);
        return;
    }
#endif
    binary_bf16_scalar(a, b, out, count, op);
}

void tensor_simd_scale_f16(const std::uint16_t *a, float factor,
                           std::uint16_t *out, std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_f16_available()) {
        scale_f16(a, factor, out, count);
        return;
    }
#endif
    scale_f16_scalar(a, factor, out, count);
}

void tensor_simd_scale_bf16(const std::uint16_t *a, float factor,
                            std::uint16_t *out, std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
        scale_bf16(a, factor, out, count);
        return;
    }
#endif
    scale_bf16_scalar(a, factor, out, count);
}

double tensor_simd_sum_f16(const std::uint16_t *a, std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_f16_available())
        return sum_f16(a, count);
#endif
    return sum_f16_scalar(a, count);
}

double tensor_simd_sum_bf16(const std::uint16_t *a, std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available())
        return sum_bf16(a, count);
#endif
    return sum_bf16_scalar(a, count);
}

double tensor_simd_min_f16(const std::uint16_t *a, std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_f16_available())
        return min_f16(a, count);
#endif
    return min_f16_scalar(a, count);
}

double tensor_simd_max_f16(const std::uint16_t *a, std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_f16_available())
        return max_f16(a, count);
#endif
    return max_f16_scalar(a, count);
}

double tensor_simd_min_bf16(const std::uint16_t *a, std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available())
        return min_bf16(a, count);
#endif
    return min_bf16_scalar(a, count);
}

double tensor_simd_max_bf16(const std::uint16_t *a, std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available())
        return max_bf16(a, count);
#endif
    return max_bf16_scalar(a, count);
}

/* Each public wrapper checks runtime SIMD selection and otherwise calls the
 * scalar reference used by SKI_SIMD=OFF. */
void tensor_simd_add_c64(const float *a, const float *b, float *out,
                         std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        add_c64_avx2(a, b, out, count);
#elif SKI_TENSOR_NEON
        add_c64_neon(a, b, out, count);
#endif
        return;
    }
#endif
    binary_complex_scalar(a, b, out, count, TENSOR_ADD);
}

void tensor_simd_sub_c64(const float *a, const float *b, float *out,
                         std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        sub_c64_avx2(a, b, out, count);
#elif SKI_TENSOR_NEON
        sub_c64_neon(a, b, out, count);
#endif
        return;
    }
#endif
    binary_complex_scalar(a, b, out, count, TENSOR_SUB);
}

void tensor_simd_mul_c64(const float *a, const float *b, float *out,
                         std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        mul_c64_avx2(a, b, out, count);
#elif SKI_TENSOR_NEON
        mul_c64_neon(a, b, out, count);
#endif
        return;
    }
#endif
    binary_complex_scalar(a, b, out, count, TENSOR_MUL);
}

void tensor_simd_div_c64(const float *a, const float *b, float *out,
                         std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        div_c64_avx2(a, b, out, count);
#elif SKI_TENSOR_NEON
        div_c64_neon(a, b, out, count);
#endif
        return;
    }
#endif
    binary_complex_scalar(a, b, out, count, TENSOR_DIV);
}

void tensor_simd_add_c128(const double *a, const double *b, double *out,
                          std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        add_c128_avx2(a, b, out, count);
#elif SKI_TENSOR_NEON
        add_c128_neon(a, b, out, count);
#endif
        return;
    }
#endif
    binary_complex_scalar(a, b, out, count, TENSOR_ADD);
}

void tensor_simd_sub_c128(const double *a, const double *b, double *out,
                          std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        sub_c128_avx2(a, b, out, count);
#elif SKI_TENSOR_NEON
        sub_c128_neon(a, b, out, count);
#endif
        return;
    }
#endif
    binary_complex_scalar(a, b, out, count, TENSOR_SUB);
}

void tensor_simd_mul_c128(const double *a, const double *b, double *out,
                          std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        mul_c128_avx2(a, b, out, count);
#elif SKI_TENSOR_NEON
        mul_c128_neon(a, b, out, count);
#endif
        return;
    }
#endif
    binary_complex_scalar(a, b, out, count, TENSOR_MUL);
}

void tensor_simd_div_c128(const double *a, const double *b, double *out,
                          std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        div_c128_avx2(a, b, out, count);
#elif SKI_TENSOR_NEON
        div_c128_neon(a, b, out, count);
#endif
        return;
    }
#endif
    binary_complex_scalar(a, b, out, count, TENSOR_DIV);
}

void tensor_simd_scale_c64(const float *a, float factor, float *out,
                           std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
        scale_f32(a, factor, out, count * 2);
        return;
    }
#endif
    tensor_kernel_scale_f32(a, factor, out, count * 2);
}

void tensor_simd_scale_c128(const double *a, double factor, double *out,
                            std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
        scale_f64(a, factor, out, count * 2);
        return;
    }
#endif
    tensor_kernel_scale_f64(a, factor, out, count * 2);
}

void tensor_simd_conj_c64(const float *a, float *out, std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        conj_c64_avx2(a, out, count);
#elif SKI_TENSOR_NEON
        conj_c64_neon(a, out, count);
#endif
        return;
    }
#endif
    conj_complex_scalar(a, out, count);
}

void tensor_simd_conj_c128(const double *a, double *out, std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        conj_c128_avx2(a, out, count);
#elif SKI_TENSOR_NEON
        conj_c128_neon(a, out, count);
#endif
        return;
    }
#endif
    conj_complex_scalar(a, out, count);
}

bool tensor_simd_any_zero_denom_c64(const float *b, std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        return any_zero_denom_c64_avx2(b, count);
#elif SKI_TENSOR_NEON
        return any_zero_denom_c64_neon(b, count);
#endif
    }
#endif
    return any_zero_denom_scalar(b, count);
}

bool tensor_simd_any_zero_denom_c128(const double *b, std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        return any_zero_denom_c128_avx2(b, count);
#elif SKI_TENSOR_NEON
        return any_zero_denom_c128_neon(b, count);
#endif
    }
#endif
    return any_zero_denom_scalar(b, count);
}

void tensor_simd_from_parts_c64(const float *real, const float *imag,
                                float *out, std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        from_parts_c64_avx2(real, imag, out, count);
#elif SKI_TENSOR_NEON
        from_parts_c64_neon(real, imag, out, count);
#endif
        return;
    }
#endif
    from_parts_scalar(real, imag, out, count);
}

void tensor_simd_from_parts_c128(const double *real, const double *imag,
                                 double *out, std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        from_parts_c128_avx2(real, imag, out, count);
#elif SKI_TENSOR_NEON
        from_parts_c128_neon(real, imag, out, count);
#endif
        return;
    }
#endif
    from_parts_scalar(real, imag, out, count);
}

void tensor_simd_real_part_c64(const float *a, float *out, std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        real_part_c64_avx2(a, out, count);
#elif SKI_TENSOR_NEON
        real_part_c64_neon(a, out, count);
#endif
        return;
    }
#endif
    real_part_scalar(a, out, count);
}

void tensor_simd_real_part_c128(const double *a, double *out,
                                std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        real_part_c128_avx2(a, out, count);
#elif SKI_TENSOR_NEON
        real_part_c128_neon(a, out, count);
#endif
        return;
    }
#endif
    real_part_scalar(a, out, count);
}

void tensor_simd_imag_part_c64(const float *a, float *out, std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        imag_part_c64_avx2(a, out, count);
#elif SKI_TENSOR_NEON
        imag_part_c64_neon(a, out, count);
#endif
        return;
    }
#endif
    imag_part_scalar(a, out, count);
}

void tensor_simd_imag_part_c128(const double *a, double *out,
                                std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        imag_part_c128_avx2(a, out, count);
#elif SKI_TENSOR_NEON
        imag_part_c128_neon(a, out, count);
#endif
        return;
    }
#endif
    imag_part_scalar(a, out, count);
}

void tensor_simd_matmul_c64(const float *a, const float *b, float *out,
                            std::size_t m, std::size_t k, std::size_t n) {
#if SKI_TENSOR_SIMD
    if (simd_fma_available()) {
#if SKI_TENSOR_AVX2
        matmul_c64_avx2_fma(a, b, out, m, k, n);
#elif SKI_TENSOR_NEON
        matmul_c64_neon(a, b, out, m, k, n);
#endif
        return;
    }
#endif
    matmul_complex_scalar(a, b, out, m, k, n);
}

void tensor_simd_matmul_c128(const double *a, const double *b, double *out,
                             std::size_t m, std::size_t k, std::size_t n) {
#if SKI_TENSOR_SIMD
    if (simd_fma_available()) {
#if SKI_TENSOR_AVX2
        matmul_c128_avx2_fma(a, b, out, m, k, n);
#elif SKI_TENSOR_NEON
        matmul_c128_neon(a, b, out, m, k, n);
#endif
        return;
    }
#endif
    matmul_complex_scalar(a, b, out, m, k, n);
}

void tensor_simd_jacobi_dots_f64(const double *x, const double *y,
                                 std::size_t count, double *xx, double *yy,
                                 double *xy) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        jacobi_dots_f64_avx2(x, y, count, xx, yy, xy);
#elif SKI_TENSOR_NEON
        jacobi_dots_f64_neon(x, y, count, xx, yy, xy);
#endif
        return;
    }
#endif
    jacobi_dots_f64_scalar(x, y, count, xx, yy, xy);
}

void tensor_simd_jacobi_rotate_f64(double *x, double *y, std::size_t count,
                                   double c, double s) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        jacobi_rotate_f64_avx2(x, y, count, c, s);
#elif SKI_TENSOR_NEON
        jacobi_rotate_f64_neon(x, y, count, c, s);
#endif
        return;
    }
#endif
    jacobi_rotate_f64_scalar(x, y, count, c, s);
}

double tensor_simd_max_abs_f32(const float *a, std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        return max_abs_f32_avx2(a, count);
#elif SKI_TENSOR_NEON
        return max_abs_f32_neon(a, count);
#endif
    }
#endif
    return max_abs_scalar(a, count);
}

double tensor_simd_max_abs_f64(const double *a, std::size_t count) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        return max_abs_f64_avx2(a, count);
#elif SKI_TENSOR_NEON
        return max_abs_f64_neon(a, count);
#endif
    }
#endif
    return max_abs_scalar(a, count);
}

void tensor_simd_max_abs_axis_f32(const float *a, std::size_t outer,
                                  std::size_t axis, double *max_out) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        max_abs_axis_f32_avx2(a, outer, axis, max_out);
#elif SKI_TENSOR_NEON
        max_abs_axis_f32_neon(a, outer, axis, max_out);
#endif
        return;
    }
#endif
    max_abs_axis_scalar(a, outer, axis, max_out);
}

void tensor_simd_max_abs_axis_f64(const double *a, std::size_t outer,
                                  std::size_t axis, double *max_out) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        max_abs_axis_f64_avx2(a, outer, axis, max_out);
#elif SKI_TENSOR_NEON
        max_abs_axis_f64_neon(a, outer, axis, max_out);
#endif
        return;
    }
#endif
    max_abs_axis_scalar(a, outer, axis, max_out);
}

void tensor_simd_quantize_i8_f32(const float *a, std::int8_t *out,
                                 std::size_t count, double scale, int qmax) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        quantize_i8_f32_avx2(a, out, count, scale, qmax);
#elif SKI_TENSOR_NEON
        quantize_i8_f32_neon(a, out, count, scale, qmax);
#endif
        return;
    }
#endif
    quantize_i8_scalar(a, out, count, scale, qmax);
}

void tensor_simd_quantize_i8_f64(const double *a, std::int8_t *out,
                                 std::size_t count, double scale, int qmax) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        quantize_i8_f64_avx2(a, out, count, scale, qmax);
#elif SKI_TENSOR_NEON
        quantize_i8_f64_neon(a, out, count, scale, qmax);
#endif
        return;
    }
#endif
    quantize_i8_scalar(a, out, count, scale, qmax);
}

void tensor_simd_quantize_i8_axis_f32(const float *a, std::int8_t *out,
                                      std::size_t outer, std::size_t axis,
                                      const double *scales, int qmax) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        quantize_i8_axis_f32_avx2(a, out, outer, axis, scales, qmax);
#elif SKI_TENSOR_NEON
        quantize_i8_axis_f32_neon(a, out, outer, axis, scales, qmax);
#endif
        return;
    }
#endif
    quantize_i8_axis_scalar(a, out, outer, axis, scales, qmax);
}

void tensor_simd_quantize_i8_axis_f64(const double *a, std::int8_t *out,
                                      std::size_t outer, std::size_t axis,
                                      const double *scales, int qmax) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        quantize_i8_axis_f64_avx2(a, out, outer, axis, scales, qmax);
#elif SKI_TENSOR_NEON
        quantize_i8_axis_f64_neon(a, out, outer, axis, scales, qmax);
#endif
        return;
    }
#endif
    quantize_i8_axis_scalar(a, out, outer, axis, scales, qmax);
}

void tensor_simd_dequantize_i8_f32(const std::int8_t *a, float *out,
                                   std::size_t count, double scale) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        dequantize_i8_f32_avx2(a, out, count, scale);
#elif SKI_TENSOR_NEON
        dequantize_i8_f32_neon(a, out, count, scale);
#endif
        return;
    }
#endif
    dequantize_scalar(a, out, count, scale);
}

void tensor_simd_dequantize_i8_f64(const std::int8_t *a, double *out,
                                   std::size_t count, double scale) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        dequantize_i8_f64_avx2(a, out, count, scale);
#elif SKI_TENSOR_NEON
        dequantize_i8_f64_neon(a, out, count, scale);
#endif
        return;
    }
#endif
    dequantize_scalar(a, out, count, scale);
}

void tensor_simd_dequantize_i32_f32(const std::int32_t *a, float *out,
                                    std::size_t count, double scale) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        dequantize_i32_f32_avx2(a, out, count, scale);
#elif SKI_TENSOR_NEON
        dequantize_i32_f32_neon(a, out, count, scale);
#endif
        return;
    }
#endif
    dequantize_scalar(a, out, count, scale);
}

void tensor_simd_dequantize_i32_f64(const std::int32_t *a, double *out,
                                    std::size_t count, double scale) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        dequantize_i32_f64_avx2(a, out, count, scale);
#elif SKI_TENSOR_NEON
        dequantize_i32_f64_neon(a, out, count, scale);
#endif
        return;
    }
#endif
    dequantize_scalar(a, out, count, scale);
}

void tensor_simd_dequantize_axis_i8_f32(const std::int8_t *a, float *out,
                                        std::size_t outer, std::size_t axis,
                                        const double *scales) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        dequantize_axis_i8_f32_avx2(a, out, outer, axis, scales);
#elif SKI_TENSOR_NEON
        dequantize_axis_i8_f32_neon(a, out, outer, axis, scales);
#endif
        return;
    }
#endif
    dequantize_axis_scalar(a, out, outer, axis, scales);
}

void tensor_simd_dequantize_axis_i8_f64(const std::int8_t *a, double *out,
                                        std::size_t outer, std::size_t axis,
                                        const double *scales) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        dequantize_axis_i8_f64_avx2(a, out, outer, axis, scales);
#elif SKI_TENSOR_NEON
        dequantize_axis_i8_f64_neon(a, out, outer, axis, scales);
#endif
        return;
    }
#endif
    dequantize_axis_scalar(a, out, outer, axis, scales);
}

void tensor_simd_dequantize_axis_i32_f32(const std::int32_t *a, float *out,
                                         std::size_t outer, std::size_t axis,
                                         const double *scales) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        dequantize_axis_i32_f32_avx2(a, out, outer, axis, scales);
#elif SKI_TENSOR_NEON
        dequantize_axis_i32_f32_neon(a, out, outer, axis, scales);
#endif
        return;
    }
#endif
    dequantize_axis_scalar(a, out, outer, axis, scales);
}

void tensor_simd_dequantize_axis_i32_f64(const std::int32_t *a, double *out,
                                         std::size_t outer, std::size_t axis,
                                         const double *scales) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        dequantize_axis_i32_f64_avx2(a, out, outer, axis, scales);
#elif SKI_TENSOR_NEON
        dequantize_axis_i32_f64_neon(a, out, outer, axis, scales);
#endif
        return;
    }
#endif
    dequantize_axis_scalar(a, out, outer, axis, scales);
}

void tensor_simd_scale_bias_i32_f32(const std::int32_t *a, float *out,
                                    std::size_t count, double scale,
                                    double bias, bool has_bias) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        scale_bias_i32_f32_avx2(a, out, count, scale, bias, has_bias);
#elif SKI_TENSOR_NEON
        scale_bias_i32_f32_neon(a, out, count, scale, bias, has_bias);
#endif
        return;
    }
#endif
    scale_bias_i32_scalar(a, out, count, scale, bias, has_bias);
}

void tensor_simd_scale_bias_i32_f64(const std::int32_t *a, double *out,
                                    std::size_t count, double scale,
                                    double bias, bool has_bias) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        scale_bias_i32_f64_avx2(a, out, count, scale, bias, has_bias);
#elif SKI_TENSOR_NEON
        scale_bias_i32_f64_neon(a, out, count, scale, bias, has_bias);
#endif
        return;
    }
#endif
    scale_bias_i32_scalar(a, out, count, scale, bias, has_bias);
}

void tensor_simd_scale_bias_i32_cols_f32(const std::int32_t *a, float *out,
                                         std::size_t rows, std::size_t cols,
                                         const double *scales,
                                         const double *bias) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        scale_bias_i32_cols_f32_avx2(a, out, rows, cols, scales, bias);
#elif SKI_TENSOR_NEON
        scale_bias_i32_cols_f32_neon(a, out, rows, cols, scales, bias);
#endif
        return;
    }
#endif
    scale_bias_i32_cols_scalar(a, out, rows, cols, scales, bias);
}

void tensor_simd_scale_bias_i32_cols_f64(const std::int32_t *a, double *out,
                                         std::size_t rows, std::size_t cols,
                                         const double *scales,
                                         const double *bias) {
#if SKI_TENSOR_SIMD
    if (simd_kernels_available()) {
#if SKI_TENSOR_AVX2
        scale_bias_i32_cols_f64_avx2(a, out, rows, cols, scales, bias);
#elif SKI_TENSOR_NEON
        scale_bias_i32_cols_f64_neon(a, out, rows, cols, scales, bias);
#endif
        return;
    }
#endif
    scale_bias_i32_cols_scalar(a, out, rows, cols, scales, bias);
}
