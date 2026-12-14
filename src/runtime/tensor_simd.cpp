#include "tensor_simd.h"
#include "tensor.h"
#include "tensor_kernels.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <vector>

#ifndef SKI_SIMD
#define SKI_SIMD 0
#endif

#if SKI_SIMD && (defined(__x86_64__) || defined(_M_X64)) && \
    (defined(__GNUC__) || defined(__clang__))
#define SKI_TENSOR_AVX2 1
#include <immintrin.h>
#define SKI_AVX2_TARGET __attribute__((target("avx2")))
#define SKI_AVX2_F16C_TARGET __attribute__((target("avx2,f16c,fma")))
#define SKI_AVX2_FMA_TARGET __attribute__((target("avx2,fma")))
#else
#define SKI_TENSOR_AVX2 0
#define SKI_AVX2_TARGET
#endif

namespace {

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
        return __builtin_cpu_supports("f16c") != 0 &&
               __builtin_cpu_supports("fma") != 0;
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

SKI_AVX2_F16C_TARGET void matmul_f16(const std::uint16_t *a,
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
                sum += row[p] * tensor_half_to_float(b[p * n + j]);
            out[i * n + j] = tensor_float_to_half(sum);
        }
    }
}

SKI_AVX2_FMA_TARGET __m256 load_bf16(const std::uint16_t *p) {
    const __m128i packed = _mm_loadu_si128(
        reinterpret_cast<const __m128i *>(p));
    __m256i wide = _mm256_cvtepu16_epi32(packed);
    wide = _mm256_slli_epi32(wide, 16);
    return _mm256_castsi256_ps(wide);
}

SKI_AVX2_FMA_TARGET void store_bf16(std::uint16_t *p, __m256 value) {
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
                sum += row[p] * tensor_bf16_to_float(b[p * n + j]);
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

SKI_AVX2_FMA_TARGET void binary_bf16(const std::uint16_t *a,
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

SKI_AVX2_FMA_TARGET void scale_bf16(const std::uint16_t *a, float factor,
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

SKI_AVX2_FMA_TARGET double sum_bf16(const std::uint16_t *a,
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

SKI_AVX2_FMA_TARGET double min_bf16(const std::uint16_t *a,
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

SKI_AVX2_FMA_TARGET double max_bf16(const std::uint16_t *a,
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

#endif // SKI_TENSOR_AVX2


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

void matmul_f16_scalar(const std::uint16_t *a, const std::uint16_t *b,
                       std::uint16_t *out, std::size_t m, std::size_t k,
                       std::size_t n) {
    for (std::size_t i = 0; i < m; ++i) {
        for (std::size_t j = 0; j < n; ++j) {
            double sum = 0.0;
            for (std::size_t p = 0; p < k; ++p)
                sum += static_cast<double>(tensor_half_to_float(a[i * k + p])) *
                       static_cast<double>(tensor_half_to_float(b[p * n + j]));
            out[i * n + j] = tensor_float_to_half(static_cast<float>(sum));
        }
    }
}

void matmul_bf16_scalar(const std::uint16_t *a, const std::uint16_t *b,
                        std::uint16_t *out, std::size_t m, std::size_t k,
                        std::size_t n) {
    for (std::size_t i = 0; i < m; ++i) {
        for (std::size_t j = 0; j < n; ++j) {
            double sum = 0.0;
            for (std::size_t p = 0; p < k; ++p)
                sum += static_cast<double>(tensor_bf16_to_float(a[i * k + p])) *
                       static_cast<double>(tensor_bf16_to_float(b[p * n + j]));
            out[i * n + j] = tensor_float_to_bf16(static_cast<float>(sum));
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

} // namespace

bool tensor_simd_avx2_enabled() {
#if SKI_TENSOR_AVX2
    const char *level = std::getenv("SKI_SIMD_LEVEL");
    if (level && std::strcmp(level, "scalar") == 0)
        return false;
    if (level && std::strcmp(level, "avx2") == 0)
        return avx2_available();
    return avx2_available();
#else
    return false;
#endif
}

void tensor_simd_add_f32(const float *a, const float *b, float *out,
                         std::size_t count) {
#if SKI_TENSOR_AVX2
    add_f32(a, b, out, count);
#else
    tensor_kernel_binary_f32(a, b, out, count, TENSOR_ADD);
#endif
}
void tensor_simd_add_f64(const double *a, const double *b, double *out,
                         std::size_t count) {
#if SKI_TENSOR_AVX2
    add_f64(a, b, out, count);
#else
    tensor_kernel_binary_f64(a, b, out, count, TENSOR_ADD);
#endif
}
void tensor_simd_sub_f32(const float *a, const float *b, float *out,
                         std::size_t count) {
#if SKI_TENSOR_AVX2
    sub_f32(a, b, out, count);
#else
    tensor_kernel_binary_f32(a, b, out, count, TENSOR_SUB);
#endif
}
void tensor_simd_sub_f64(const double *a, const double *b, double *out,
                         std::size_t count) {
#if SKI_TENSOR_AVX2
    sub_f64(a, b, out, count);
#else
    tensor_kernel_binary_f64(a, b, out, count, TENSOR_SUB);
#endif
}
void tensor_simd_mul_f32(const float *a, const float *b, float *out,
                         std::size_t count) {
#if SKI_TENSOR_AVX2
    mul_f32(a, b, out, count);
#else
    tensor_kernel_binary_f32(a, b, out, count, TENSOR_MUL);
#endif
}
void tensor_simd_mul_f64(const double *a, const double *b, double *out,
                         std::size_t count) {
#if SKI_TENSOR_AVX2
    mul_f64(a, b, out, count);
#else
    tensor_kernel_binary_f64(a, b, out, count, TENSOR_MUL);
#endif
}
void tensor_simd_div_f32(const float *a, const float *b, float *out,
                         std::size_t count) {
#if SKI_TENSOR_AVX2
    div_f32(a, b, out, count);
#else
    tensor_kernel_binary_f32(a, b, out, count, TENSOR_DIV);
#endif
}
void tensor_simd_div_f64(const double *a, const double *b, double *out,
                         std::size_t count) {
#if SKI_TENSOR_AVX2
    div_f64(a, b, out, count);
#else
    tensor_kernel_binary_f64(a, b, out, count, TENSOR_DIV);
#endif
}
void tensor_simd_scale_f32(const float *a, float factor, float *out,
                           std::size_t count) {
#if SKI_TENSOR_AVX2
    scale_f32(a, factor, out, count);
#else
    tensor_kernel_scale_f32(a, factor, out, count);
#endif
}
void tensor_simd_scale_f64(const double *a, double factor, double *out,
                           std::size_t count) {
#if SKI_TENSOR_AVX2
    scale_f64(a, factor, out, count);
#else
    tensor_kernel_scale_f64(a, factor, out, count);
#endif
}

double tensor_simd_sum_f32(const float *a, std::size_t count) {
#if SKI_TENSOR_AVX2
    return sum_f32(a, count);
#else
    return tensor_kernel_sum_f32(a, count);
#endif
}
double tensor_simd_sum_f64(const double *a, std::size_t count) {
#if SKI_TENSOR_AVX2
    return sum_f64(a, count);
#else
    return tensor_kernel_sum_f64(a, count);
#endif
}
double tensor_simd_min_f32(const float *a, std::size_t count) {
#if SKI_TENSOR_AVX2
    return min_f32(a, count);
#else
    return tensor_kernel_min_f32(a, count);
#endif
}
double tensor_simd_min_f64(const double *a, std::size_t count) {
#if SKI_TENSOR_AVX2
    return min_f64(a, count);
#else
    return tensor_kernel_min_f64(a, count);
#endif
}
double tensor_simd_max_f32(const float *a, std::size_t count) {
#if SKI_TENSOR_AVX2
    return max_f32(a, count);
#else
    return tensor_kernel_max_f32(a, count);
#endif
}
double tensor_simd_max_f64(const double *a, std::size_t count) {
#if SKI_TENSOR_AVX2
    return max_f64(a, count);
#else
    return tensor_kernel_max_f64(a, count);
#endif
}
void tensor_simd_matmul_f32(const float *a, const float *b, float *out,
                            std::size_t m, std::size_t k, std::size_t n) {
#if SKI_TENSOR_AVX2
    matmul_f32(a, b, out, m, k, n);
#else
    tensor_kernel_matmul_f32(a, b, out, m, k, n);
#endif
}
void tensor_simd_matmul_f64(const double *a, const double *b, double *out,
                            std::size_t m, std::size_t k, std::size_t n) {
#if SKI_TENSOR_AVX2
    matmul_f64(a, b, out, m, k, n);
#else
    tensor_kernel_matmul_f64(a, b, out, m, k, n);
#endif
}


std::uint64_t tensor_simd_sum_u8(const std::uint8_t *a, std::size_t count) {
#if SKI_TENSOR_AVX2
    if (tensor_simd_avx2_enabled())
        return sum_u8(a, count);
#endif
    return sum_unsigned_scalar(a, count);
}
std::uint64_t tensor_simd_sum_u16(const std::uint16_t *a, std::size_t count) {
#if SKI_TENSOR_AVX2
    if (tensor_simd_avx2_enabled())
        return sum_u16(a, count);
#endif
    return sum_unsigned_scalar(a, count);
}
std::uint64_t tensor_simd_sum_u32(const std::uint32_t *a, std::size_t count) {
#if SKI_TENSOR_AVX2
    if (tensor_simd_avx2_enabled())
        return sum_u32(a, count);
#endif
    return sum_unsigned_scalar(a, count);
}
std::uint64_t tensor_simd_min_u8(const std::uint8_t *a, std::size_t count) {
#if SKI_TENSOR_AVX2
    if (tensor_simd_avx2_enabled())
        return min_u8(a, count);
#endif
    return min_unsigned_scalar(a, count);
}
std::uint64_t tensor_simd_min_u16(const std::uint16_t *a, std::size_t count) {
#if SKI_TENSOR_AVX2
    if (tensor_simd_avx2_enabled())
        return min_u16(a, count);
#endif
    return min_unsigned_scalar(a, count);
}
std::uint64_t tensor_simd_min_u32(const std::uint32_t *a, std::size_t count) {
#if SKI_TENSOR_AVX2
    if (tensor_simd_avx2_enabled())
        return min_u32(a, count);
#endif
    return min_unsigned_scalar(a, count);
}
std::uint64_t tensor_simd_max_u8(const std::uint8_t *a, std::size_t count) {
#if SKI_TENSOR_AVX2
    if (tensor_simd_avx2_enabled())
        return max_u8(a, count);
#endif
    return max_unsigned_scalar(a, count);
}
std::uint64_t tensor_simd_max_u16(const std::uint16_t *a, std::size_t count) {
#if SKI_TENSOR_AVX2
    if (tensor_simd_avx2_enabled())
        return max_u16(a, count);
#endif
    return max_unsigned_scalar(a, count);
}
std::uint64_t tensor_simd_max_u32(const std::uint32_t *a, std::size_t count) {
#if SKI_TENSOR_AVX2
    if (tensor_simd_avx2_enabled())
        return max_u32(a, count);
#endif
    return max_unsigned_scalar(a, count);
}

void tensor_simd_matmul_u8(const std::uint8_t *a, const std::uint8_t *b,
                           std::int32_t *out, std::size_t m, std::size_t k,
                           std::size_t n) {
#if SKI_TENSOR_AVX2
    if (tensor_simd_avx2_enabled()) {
        matmul_u8(a, b, out, m, k, n);
        return;
    }
#endif
    matmul_u8_scalar(a, b, out, m, k, n);
}

void tensor_simd_matmul_i8(const std::int8_t *a, const std::int8_t *b,
                           std::int32_t *out, std::size_t m, std::size_t k,
                           std::size_t n) {
#if SKI_TENSOR_AVX2
    if (tensor_simd_avx2_enabled()) {
        matmul_i8(a, b, out, m, k, n);
        return;
    }
#endif
    matmul_i8_scalar(a, b, out, m, k, n);
}

void tensor_simd_matmul_f16(const std::uint16_t *a, const std::uint16_t *b,
                            std::uint16_t *out, std::size_t m, std::size_t k,
                            std::size_t n) {
#if SKI_TENSOR_AVX2
    if (tensor_simd_avx2_enabled() && f16c_available()) {
        matmul_f16(a, b, out, m, k, n);
        return;
    }
#endif
    matmul_f16_scalar(a, b, out, m, k, n);
}

void tensor_simd_matmul_bf16(const std::uint16_t *a,
                             const std::uint16_t *b, std::uint16_t *out,
                             std::size_t m, std::size_t k, std::size_t n) {
#if SKI_TENSOR_AVX2
    if (tensor_simd_avx2_enabled() && fma_available()) {
        matmul_bf16(a, b, out, m, k, n);
        return;
    }
#endif
    matmul_bf16_scalar(a, b, out, m, k, n);
}

void tensor_simd_binary_f16(const std::uint16_t *a, const std::uint16_t *b,
                            std::uint16_t *out, std::size_t count, int op) {
#if SKI_TENSOR_AVX2
    if (tensor_simd_avx2_enabled() && f16c_available()) {
        binary_f16(a, b, out, count, op);
        return;
    }
#endif
    binary_f16_scalar(a, b, out, count, op);
}

void tensor_simd_binary_bf16(const std::uint16_t *a, const std::uint16_t *b,
                             std::uint16_t *out, std::size_t count, int op) {
#if SKI_TENSOR_AVX2
    if (tensor_simd_avx2_enabled() && fma_available()) {
        binary_bf16(a, b, out, count, op);
        return;
    }
#endif
    binary_bf16_scalar(a, b, out, count, op);
}

void tensor_simd_scale_f16(const std::uint16_t *a, float factor,
                           std::uint16_t *out, std::size_t count) {
#if SKI_TENSOR_AVX2
    if (tensor_simd_avx2_enabled() && f16c_available()) {
        scale_f16(a, factor, out, count);
        return;
    }
#endif
    scale_f16_scalar(a, factor, out, count);
}

void tensor_simd_scale_bf16(const std::uint16_t *a, float factor,
                            std::uint16_t *out, std::size_t count) {
#if SKI_TENSOR_AVX2
    if (tensor_simd_avx2_enabled() && fma_available()) {
        scale_bf16(a, factor, out, count);
        return;
    }
#endif
    scale_bf16_scalar(a, factor, out, count);
}

double tensor_simd_sum_f16(const std::uint16_t *a, std::size_t count) {
#if SKI_TENSOR_AVX2
    if (tensor_simd_avx2_enabled() && f16c_available())
        return sum_f16(a, count);
#endif
    return sum_f16_scalar(a, count);
}

double tensor_simd_sum_bf16(const std::uint16_t *a, std::size_t count) {
#if SKI_TENSOR_AVX2
    if (tensor_simd_avx2_enabled() && fma_available())
        return sum_bf16(a, count);
#endif
    return sum_bf16_scalar(a, count);
}

double tensor_simd_min_f16(const std::uint16_t *a, std::size_t count) {
#if SKI_TENSOR_AVX2
    if (tensor_simd_avx2_enabled() && f16c_available())
        return min_f16(a, count);
#endif
    return min_f16_scalar(a, count);
}

double tensor_simd_max_f16(const std::uint16_t *a, std::size_t count) {
#if SKI_TENSOR_AVX2
    if (tensor_simd_avx2_enabled() && f16c_available())
        return max_f16(a, count);
#endif
    return max_f16_scalar(a, count);
}

double tensor_simd_min_bf16(const std::uint16_t *a, std::size_t count) {
#if SKI_TENSOR_AVX2
    if (tensor_simd_avx2_enabled() && fma_available())
        return min_bf16(a, count);
#endif
    return min_bf16_scalar(a, count);
}

double tensor_simd_max_bf16(const std::uint16_t *a, std::size_t count) {
#if SKI_TENSOR_AVX2
    if (tensor_simd_avx2_enabled() && fma_available())
        return max_bf16(a, count);
#endif
    return max_bf16_scalar(a, count);
}
