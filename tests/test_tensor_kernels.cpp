#include "cpu_cache.h"
#include "tensor_kernels.h"
#include "tensor_linalg.h"
#include "tensor_op.h"
#include "tensor_parallel.h"
#include "tensor_simd.h"

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <vector>

namespace {

bool close_enough(double left, double right, double epsilon) {
    if (left == right)
        return true;
    if (!std::isfinite(left) || !std::isfinite(right))
        return false;
    return std::fabs(left - right) <=
           epsilon * (1.0 + std::fmax(std::fabs(left), std::fabs(right)));
}

template <typename T>
void fill_pair(std::vector<T> &left, std::vector<T> &right,
               std::size_t count) {
    left.resize(count);
    right.resize(count);
    for (std::size_t i = 0; i < count; ++i) {
        left[i] = (T)((i % 17) - 8) * (T)0.25;
        right[i] = (T)((i % 11) + 1) * (T)0.5;
    }
}

bool check_binary_f32(std::size_t count) {
    std::vector<float> left;
    std::vector<float> right;
    fill_pair(left, right, count);
    for (tensor_binary_kind op : {TENSOR_ADD, TENSOR_SUB, TENSOR_MUL,
                                  TENSOR_DIV}) {
        std::vector<float> scalar(count);
        std::vector<float> simd(count);
        tensor_kernel_binary_f32(left.data(), right.data(), scalar.data(),
                                 count, op);
        switch (op) {
            case TENSOR_ADD:
                tensor_simd_add_f32(left.data(), right.data(), simd.data(),
                                    count);
                break;
            case TENSOR_SUB:
                tensor_simd_sub_f32(left.data(), right.data(), simd.data(),
                                    count);
                break;
            case TENSOR_MUL:
                tensor_simd_mul_f32(left.data(), right.data(), simd.data(),
                                    count);
                break;
            case TENSOR_DIV:
                tensor_simd_div_f32(left.data(), right.data(), simd.data(),
                                    count);
                break;
        }
        for (std::size_t i = 0; i < count; ++i) {
            if (!close_enough(scalar[i], simd[i], 1e-6)) {
                std::fprintf(stderr,
                             "f32 binary mismatch count=%zu op=%d index=%zu\n",
                             count, (int)op, i);
                return false;
            }
        }
    }
    return true;
}

bool check_binary_f64(std::size_t count) {
    std::vector<double> left;
    std::vector<double> right;
    fill_pair(left, right, count);
    for (tensor_binary_kind op : {TENSOR_ADD, TENSOR_SUB, TENSOR_MUL,
                                  TENSOR_DIV}) {
        std::vector<double> scalar(count);
        std::vector<double> simd(count);
        tensor_kernel_binary_f64(left.data(), right.data(), scalar.data(),
                                 count, op);
        switch (op) {
            case TENSOR_ADD:
                tensor_simd_add_f64(left.data(), right.data(), simd.data(),
                                    count);
                break;
            case TENSOR_SUB:
                tensor_simd_sub_f64(left.data(), right.data(), simd.data(),
                                    count);
                break;
            case TENSOR_MUL:
                tensor_simd_mul_f64(left.data(), right.data(), simd.data(),
                                    count);
                break;
            case TENSOR_DIV:
                tensor_simd_div_f64(left.data(), right.data(), simd.data(),
                                    count);
                break;
        }
        for (std::size_t i = 0; i < count; ++i) {
            if (!close_enough(scalar[i], simd[i], 1e-12)) {
                std::fprintf(stderr,
                             "f64 binary mismatch count=%zu op=%d index=%zu\n",
                             count, (int)op, i);
                return false;
            }
        }
    }
    return true;
}

bool check_reductions(std::size_t count) {
    std::vector<float> f32(count);
    std::vector<double> f64(count);
    for (std::size_t i = 0; i < count; ++i) {
        f32[i] = (float)((i % 17) - 8) * 0.25f;
        f64[i] = (double)((i % 17) - 8) * 0.25;
    }
    const double f32_sum_scalar = tensor_kernel_sum_f32(f32.data(), count);
    const double f32_sum_simd = tensor_simd_sum_f32(f32.data(), count);
    if (!close_enough(f32_sum_scalar, f32_sum_simd, 1e-6)) {
        std::fprintf(stderr, "f32 sum mismatch count=%zu\n", count);
        return false;
    }
    const double f64_sum_scalar = tensor_kernel_sum_f64(f64.data(), count);
    const double f64_sum_simd = tensor_simd_sum_f64(f64.data(), count);
    if (!close_enough(f64_sum_scalar, f64_sum_simd, 1e-12)) {
        std::fprintf(stderr, "f64 sum mismatch count=%zu\n", count);
        return false;
    }
    if (!close_enough(tensor_kernel_min_f32(f32.data(), count),
                      tensor_simd_min_f32(f32.data(), count), 1e-6) ||
        !close_enough(tensor_kernel_max_f32(f32.data(), count),
                      tensor_simd_max_f32(f32.data(), count), 1e-6) ||
        !close_enough(tensor_kernel_min_f64(f64.data(), count),
                      tensor_simd_min_f64(f64.data(), count), 1e-12) ||
        !close_enough(tensor_kernel_max_f64(f64.data(), count),
                      tensor_simd_max_f64(f64.data(), count), 1e-12)) {
        std::fprintf(stderr, "reduction mismatch count=%zu\n", count);
        return false;
    }
    return true;
}

bool check_matmul_f64() {
    const std::size_t m = 5;
    const std::size_t k = 7;
    const std::size_t n = 9;
    std::vector<double> a(m * k);
    std::vector<double> b(k * n);
    for (std::size_t i = 0; i < a.size(); ++i)
        a[i] = (double)((i % 13) - 6) * 0.5;
    for (std::size_t i = 0; i < b.size(); ++i)
        b[i] = (double)((i % 9) + 1) * 0.25;
    std::vector<double> scalar(m * n);
    std::vector<double> simd(m * n);
    tensor_kernel_matmul_f64(a.data(), b.data(), scalar.data(), m, k, n);
    tensor_simd_matmul_f64(a.data(), b.data(), simd.data(), m, k, n);
    for (std::size_t i = 0; i < scalar.size(); ++i) {
        if (!close_enough(scalar[i], simd[i], 1e-12)) {
            std::fprintf(stderr, "f64 matmul mismatch index=%zu\n", i);
            return false;
        }
    }
    return true;
}

template <typename T>
void complex_binary_reference(const std::vector<T> &left,
                              const std::vector<T> &right,
                              std::vector<T> &out, tensor_binary_kind op) {
    const std::size_t count = left.size() / 2;
    out.assign(left.size(), T(0));
    for (std::size_t i = 0; i < count; ++i) {
        const double ar = static_cast<double>(left[2 * i]);
        const double ai = static_cast<double>(left[2 * i + 1]);
        const double br = static_cast<double>(right[2 * i]);
        const double bi = static_cast<double>(right[2 * i + 1]);
        double rr = 0.0;
        double ri = 0.0;
        switch (op) {
            case TENSOR_ADD: rr = ar + br; ri = ai + bi; break;
            case TENSOR_SUB: rr = ar - br; ri = ai - bi; break;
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
void complex_matmul_reference(const std::vector<T> &left,
                              const std::vector<T> &right,
                              std::vector<T> &out, std::size_t m,
                              std::size_t k, std::size_t n) {
    out.assign(2 * m * n, T(0));
    std::vector<double> row_re(n, 0.0);
    std::vector<double> row_im(n, 0.0);
    for (std::size_t i = 0; i < m; ++i) {
        std::fill(row_re.begin(), row_re.end(), 0.0);
        std::fill(row_im.begin(), row_im.end(), 0.0);
        for (std::size_t p = 0; p < k; ++p) {
            const double ar =
                static_cast<double>(left[2 * (i * k + p)]);
            const double ai =
                static_cast<double>(left[2 * (i * k + p) + 1]);
            for (std::size_t j = 0; j < n; ++j) {
                const double br =
                    static_cast<double>(right[2 * (p * n + j)]);
                const double bi =
                    static_cast<double>(right[2 * (p * n + j) + 1]);
                row_re[j] += ar * br - ai * bi;
                row_im[j] += ar * bi + ai * br;
            }
        }
        for (std::size_t j = 0; j < n; ++j) {
            out[2 * (i * n + j)] = static_cast<T>(row_re[j]);
            out[2 * (i * n + j) + 1] = static_cast<T>(row_im[j]);
        }
    }
}

template <typename T>
void fill_complex_vectors(std::vector<T> &left, std::vector<T> &right,
                          std::size_t count) {
    left.resize(2 * count);
    right.resize(2 * count);
    for (std::size_t i = 0; i < count; ++i) {
        left[2 * i] = static_cast<T>(((i % 13) - 6) * 0.5);
        left[2 * i + 1] = static_cast<T>(((i % 7) - 3) * 0.25);
        right[2 * i] = static_cast<T>(((i % 11) + 1) * 0.5);
        right[2 * i + 1] = static_cast<T>(((i % 5) - 2) * 0.5);
    }
}

void set_simd_level(const char *level) {
#if defined(_WIN32)
    _putenv_s("SKI_SIMD_LEVEL", level);
#else
    setenv("SKI_SIMD_LEVEL", level, 1);
#endif
}

void clear_simd_level() {
#if defined(_WIN32)
    _putenv_s("SKI_SIMD_LEVEL", "");
#else
    unsetenv("SKI_SIMD_LEVEL");
#endif
}

bool check_complex_binary_c64(std::size_t count) {
    std::vector<float> left;
    std::vector<float> right;
    fill_complex_vectors(left, right, count);
    for (tensor_binary_kind op : {TENSOR_ADD, TENSOR_SUB, TENSOR_MUL,
                                  TENSOR_DIV}) {
        std::vector<float> expected;
        complex_binary_reference(left, right, expected, op);
        std::vector<float> actual(2 * count, 0.0f);
        switch (op) {
            case TENSOR_ADD:
                tensor_simd_add_c64(left.data(), right.data(),
                                    actual.data(), count);
                break;
            case TENSOR_SUB:
                tensor_simd_sub_c64(left.data(), right.data(),
                                    actual.data(), count);
                break;
            case TENSOR_MUL:
                tensor_simd_mul_c64(left.data(), right.data(),
                                    actual.data(), count);
                break;
            case TENSOR_DIV:
                tensor_simd_div_c64(left.data(), right.data(),
                                    actual.data(), count);
                break;
        }
        for (std::size_t i = 0; i < actual.size(); ++i) {
            if (!close_enough(expected[i], actual[i], 1e-5)) {
                std::fprintf(stderr,
                             "c64 binary mismatch count=%zu op=%d index=%zu\n",
                             count, (int)op, i);
                return false;
            }
        }
    }
    return true;
}

bool check_complex_binary_c128(std::size_t count) {
    std::vector<double> left;
    std::vector<double> right;
    fill_complex_vectors(left, right, count);
    for (tensor_binary_kind op : {TENSOR_ADD, TENSOR_SUB, TENSOR_MUL,
                                  TENSOR_DIV}) {
        std::vector<double> expected;
        complex_binary_reference(left, right, expected, op);
        std::vector<double> actual(2 * count, 0.0);
        switch (op) {
            case TENSOR_ADD:
                tensor_simd_add_c128(left.data(), right.data(),
                                     actual.data(), count);
                break;
            case TENSOR_SUB:
                tensor_simd_sub_c128(left.data(), right.data(),
                                     actual.data(), count);
                break;
            case TENSOR_MUL:
                tensor_simd_mul_c128(left.data(), right.data(),
                                     actual.data(), count);
                break;
            case TENSOR_DIV:
                tensor_simd_div_c128(left.data(), right.data(),
                                     actual.data(), count);
                break;
        }
        for (std::size_t i = 0; i < actual.size(); ++i) {
            if (!close_enough(expected[i], actual[i], 1e-12)) {
                std::fprintf(stderr,
                             "c128 binary mismatch count=%zu op=%d index=%zu\n",
                             count, (int)op, i);
                return false;
            }
        }
    }
    return true;
}

bool check_complex_helpers() {
    const std::size_t count = 17;
    std::vector<float> left64;
    std::vector<float> right64;
    fill_complex_vectors(left64, right64, count);
    std::vector<double> left128;
    std::vector<double> right128;
    fill_complex_vectors(left128, right128, count);

    if (tensor_simd_any_zero_denom_c64(right64.data(), count) ||
        tensor_simd_any_zero_denom_c128(right128.data(), count)) {
        std::fprintf(stderr, "complex zero denominator false positive\n");
        return false;
    }
    right64[2 * 5] = 0.0f;
    right64[2 * 5 + 1] = 0.0f;
    right128[2 * 5] = 0.0;
    right128[2 * 5 + 1] = 0.0;
    if (!tensor_simd_any_zero_denom_c64(right64.data(), count) ||
        !tensor_simd_any_zero_denom_c128(right128.data(), count)) {
        std::fprintf(stderr, "complex zero denominator missed\n");
        return false;
    }
    std::vector<float> zeros64(2 * count, 0.0f);
    std::vector<double> zeros128(2 * count, 0.0);
    std::vector<float> divide64(2 * count, 1.0f);
    std::vector<double> divide128(2 * count, 1.0);
    tensor_simd_div_c64(left64.data(), zeros64.data(), divide64.data(),
                        count);
    tensor_simd_div_c128(left128.data(), zeros128.data(), divide128.data(),
                         count);
    for (std::size_t i = 0; i < divide64.size(); ++i) {
        if (divide64[i] != 0.0f || divide128[i] != 0.0) {
            std::fprintf(stderr, "complex division by zero mismatch\n");
            return false;
        }
    }

    std::vector<float> conj64(2 * count);
    std::vector<double> conj128(2 * count);
    tensor_simd_conj_c64(left64.data(), conj64.data(), count);
    tensor_simd_conj_c128(left128.data(), conj128.data(), count);
    for (std::size_t i = 0; i < count; ++i) {
        if (conj64[2 * i] != left64[2 * i] ||
            conj64[2 * i + 1] != -left64[2 * i + 1] ||
            conj128[2 * i] != left128[2 * i] ||
            conj128[2 * i + 1] != -left128[2 * i + 1]) {
            std::fprintf(stderr, "complex conjugate mismatch\n");
            return false;
        }
    }

    std::vector<float> scaled64(2 * count);
    std::vector<double> scaled128(2 * count);
    tensor_simd_scale_c64(left64.data(), 0.75f, scaled64.data(), count);
    tensor_simd_scale_c128(left128.data(), -1.25, scaled128.data(), count);
    for (std::size_t i = 0; i < left64.size(); ++i) {
        if (scaled64[i] != left64[i] * 0.75f ||
            scaled128[i] != left128[i] * -1.25) {
            std::fprintf(stderr, "complex scale mismatch\n");
            return false;
        }
    }

    std::vector<float> real64(count);
    std::vector<float> imag64(count);
    std::vector<float> rebuilt64(2 * count);
    std::vector<double> real128(count);
    std::vector<double> imag128(count);
    std::vector<double> rebuilt128(2 * count);
    tensor_simd_real_part_c64(left64.data(), real64.data(), count);
    tensor_simd_imag_part_c64(left64.data(), imag64.data(), count);
    tensor_simd_from_parts_c64(real64.data(), imag64.data(), rebuilt64.data(),
                               count);
    tensor_simd_real_part_c128(left128.data(), real128.data(), count);
    tensor_simd_imag_part_c128(left128.data(), imag128.data(), count);
    tensor_simd_from_parts_c128(real128.data(), imag128.data(),
                                rebuilt128.data(), count);
    for (std::size_t i = 0; i < count; ++i) {
        if (real64[i] != left64[2 * i] ||
            imag64[i] != left64[2 * i + 1] ||
            rebuilt64[2 * i] != left64[2 * i] ||
            rebuilt64[2 * i + 1] != left64[2 * i + 1] ||
            real128[i] != left128[2 * i] ||
            imag128[i] != left128[2 * i + 1] ||
            rebuilt128[2 * i] != left128[2 * i] ||
            rebuilt128[2 * i + 1] != left128[2 * i + 1]) {
            std::fprintf(stderr, "complex part layout mismatch\n");
            return false;
        }
    }
    return true;
}

bool check_complex_matmul_for_shape(std::size_t m, std::size_t k,
                                    std::size_t n) {
    std::vector<float> left64(2 * m * k);
    std::vector<float> right64(2 * k * n);
    for (std::size_t i = 0; i < left64.size(); ++i)
        left64[i] = static_cast<float>(((int)(i % 11) - 5) * 0.25);
    for (std::size_t i = 0; i < right64.size(); ++i)
        right64[i] = static_cast<float>(((int)(i % 9) - 4) * 0.5);
    std::vector<float> expected64;
    complex_matmul_reference(left64, right64, expected64, m, k, n);
    std::vector<float> actual64(2 * m * n, 0.0f);
    tensor_simd_matmul_c64(left64.data(), right64.data(), actual64.data(),
                           m, k, n);
    for (std::size_t i = 0; i < actual64.size(); ++i) {
        if (!close_enough(expected64[i], actual64[i], 1e-4)) {
            std::fprintf(stderr,
                         "c64 matmul mismatch shape=%zux%zux%zu index=%zu\n",
                         m, k, n, i);
            return false;
        }
    }

    std::vector<double> left128(left64.begin(), left64.end());
    std::vector<double> right128(right64.begin(), right64.end());
    std::vector<double> expected128;
    complex_matmul_reference(left128, right128, expected128, m, k, n);
    std::vector<double> actual128(2 * m * n, 0.0);
    tensor_simd_matmul_c128(left128.data(), right128.data(),
                            actual128.data(), m, k, n);
    for (std::size_t i = 0; i < actual128.size(); ++i) {
        if (!close_enough(expected128[i], actual128[i], 1e-11)) {
            std::fprintf(stderr,
                         "c128 matmul mismatch shape=%zux%zux%zu index=%zu\n",
                         m, k, n, i);
            return false;
        }
    }
    return true;
}

bool check_complex_kernels() {
    const std::size_t sizes[] = {0, 1, 2, 3, 4, 5, 7, 8, 9, 17, 33};
    for (const char *level : {"scalar", "avx2"}) {
        set_simd_level(level);
        for (std::size_t count : sizes) {
            if (!check_complex_binary_c64(count) ||
                !check_complex_binary_c128(count)) {
                clear_simd_level();
                return false;
            }
        }
        if (!check_complex_helpers() ||
            !check_complex_matmul_for_shape(3, 5, 7) ||
            !check_complex_matmul_for_shape(4, 4, 8) ||
            !check_complex_matmul_for_shape(2, 1, 1)) {
            clear_simd_level();
            return false;
        }
    }
    clear_simd_level();
    return true;
}

bool check_jacobi_kernels() {
    const std::size_t sizes[] = {0, 1, 2, 3, 4, 5, 7, 8, 9, 17, 33};
    for (const char *level : {"scalar", "avx2"}) {
        set_simd_level(level);
        for (std::size_t count : sizes) {
            std::vector<double> x(count);
            std::vector<double> y(count);
            for (std::size_t i = 0; i < count; ++i) {
                x[i] = static_cast<double>((i % 13) - 6) * 0.25;
                y[i] = static_cast<double>((i % 9) - 2) * 0.5;
            }
            double xx = 0.0, yy = 0.0, xy = 0.0;
            tensor_simd_jacobi_dots_f64(x.data(), y.data(), count, &xx, &yy,
                                        &xy);
            double expected_xx = 0.0, expected_yy = 0.0,
                   expected_xy = 0.0;
            for (std::size_t i = 0; i < count; ++i) {
                expected_xx += x[i] * x[i];
                expected_yy += y[i] * y[i];
                expected_xy += x[i] * y[i];
            }
            if (!close_enough(xx, expected_xx, 1e-12) ||
                !close_enough(yy, expected_yy, 1e-12) ||
                !close_enough(xy, expected_xy, 1e-12)) {
                std::fprintf(stderr,
                             "jacobi dots mismatch count=%zu level=%s\n",
                             count, level);
                clear_simd_level();
                return false;
            }
            const double c = 0.6;
            const double s = 0.8;
            std::vector<double> expected_x = x;
            std::vector<double> expected_y = y;
            for (std::size_t i = 0; i < count; ++i) {
                expected_x[i] = c * x[i] - s * y[i];
                expected_y[i] = s * x[i] + c * y[i];
            }
            tensor_simd_jacobi_rotate_f64(x.data(), y.data(), count, c, s);
            for (std::size_t i = 0; i < count; ++i) {
                if (!close_enough(x[i], expected_x[i], 1e-12) ||
                    !close_enough(y[i], expected_y[i], 1e-12)) {
                    std::fprintf(stderr,
                                 "jacobi rotate mismatch count=%zu level=%s\n",
                                 count, level);
                    clear_simd_level();
                    return false;
                }
            }
        }
    }
    clear_simd_level();
    return true;
}

bool check_low_precision_kernels() {
    const std::size_t m = 3;
    const std::size_t k = 5;
    const std::size_t n = 19;
    const std::size_t count = 37;
    for (int format = 0; format < 2; ++format) {
        const bool is_bf16 = format == 1;
        auto to_float = [is_bf16](std::uint16_t value) -> float {
            return is_bf16 ? tensor_bf16_to_float(value)
                           : tensor_half_to_float(value);
        };
        auto from_float = [is_bf16](float value) -> std::uint16_t {
            return is_bf16 ? tensor_float_to_bf16(value)
                           : tensor_float_to_half(value);
        };
        auto run_matmul = [is_bf16](const std::uint16_t *a,
                                    const std::uint16_t *b,
                                    std::uint16_t *out) {
            if (is_bf16)
                tensor_simd_matmul_bf16(a, b, out, m, k, n);
            else
                tensor_simd_matmul_f16(a, b, out, m, k, n);
        };
        auto run_binary = [is_bf16](const std::uint16_t *a,
                                    const std::uint16_t *b,
                                    std::uint16_t *out, int op) {
            if (is_bf16)
                tensor_simd_binary_bf16(a, b, out, count, op);
            else
                tensor_simd_binary_f16(a, b, out, count, op);
        };
        auto run_scale = [is_bf16](const std::uint16_t *a, float factor,
                                   std::uint16_t *out) {
            if (is_bf16)
                tensor_simd_scale_bf16(a, factor, out, count);
            else
                tensor_simd_scale_f16(a, factor, out, count);
        };
        auto run_sum = [is_bf16](const std::uint16_t *a) -> double {
            return is_bf16 ? tensor_simd_sum_bf16(a, count)
                           : tensor_simd_sum_f16(a, count);
        };
        auto run_min = [is_bf16](const std::uint16_t *a) -> double {
            return is_bf16 ? tensor_simd_min_bf16(a, count)
                           : tensor_simd_min_f16(a, count);
        };
        auto run_max = [is_bf16](const std::uint16_t *a) -> double {
            return is_bf16 ? tensor_simd_max_bf16(a, count)
                           : tensor_simd_max_f16(a, count);
        };

        std::vector<std::uint16_t> left(m * k);
        std::vector<std::uint16_t> right(k * n);
        for (std::size_t i = 0; i < left.size(); ++i)
            left[i] = from_float(static_cast<float>(
                (static_cast<int>(i % 11) - 5) * 0.25));
        for (std::size_t i = 0; i < right.size(); ++i)
            right[i] = from_float(static_cast<float>(
                (static_cast<int>(i % 9) - 4) * 0.5 + 0.125));
        std::vector<std::uint16_t> scalar_matmul(m * n, 0);
        std::vector<std::uint16_t> simd_matmul(m * n, 0);
        set_simd_level("scalar");
        run_matmul(left.data(), right.data(), scalar_matmul.data());
        set_simd_level("avx2");
        run_matmul(left.data(), right.data(), simd_matmul.data());
        if (scalar_matmul != simd_matmul) {
            std::fprintf(stderr,
                         "low precision matmul scalar/SIMD mismatch format=%s\n",
                         is_bf16 ? "bf16" : "f16");
            clear_simd_level();
            return false;
        }

        std::vector<std::uint16_t> x(count);
        std::vector<std::uint16_t> y(count);
        for (std::size_t i = 0; i < count; ++i) {
            x[i] = from_float(static_cast<float>(
                (static_cast<int>(i % 13) - 6) * 0.25));
            y[i] = from_float(static_cast<float>(
                1.0 + static_cast<int>(i % 5) * 0.5));
        }
        for (tensor_binary_kind op : {TENSOR_ADD, TENSOR_SUB, TENSOR_MUL,
                                      TENSOR_DIV}) {
            std::vector<std::uint16_t> scalar_out(count, 0);
            std::vector<std::uint16_t> simd_out(count, 0);
            set_simd_level("scalar");
            run_binary(x.data(), y.data(), scalar_out.data(), (int)op);
            set_simd_level("avx2");
            run_binary(x.data(), y.data(), simd_out.data(), (int)op);
            if (scalar_out != simd_out) {
                std::fprintf(
                    stderr,
                    "low precision binary scalar/SIMD mismatch format=%s op=%d\n",
                    is_bf16 ? "bf16" : "f16", (int)op);
                clear_simd_level();
                return false;
            }
        }
        std::vector<std::uint16_t> scalar_scaled(count, 0);
        std::vector<std::uint16_t> simd_scaled(count, 0);
        set_simd_level("scalar");
        run_scale(x.data(), 0.75f, scalar_scaled.data());
        set_simd_level("avx2");
        run_scale(x.data(), 0.75f, simd_scaled.data());
        if (scalar_scaled != simd_scaled) {
            std::fprintf(stderr,
                         "low precision scale scalar/SIMD mismatch format=%s\n",
                         is_bf16 ? "bf16" : "f16");
            clear_simd_level();
            return false;
        }
        set_simd_level("scalar");
        const double scalar_sum = run_sum(x.data());
        const double scalar_min = run_min(x.data());
        const double scalar_max = run_max(x.data());
        set_simd_level("avx2");
        const double simd_sum = run_sum(x.data());
        const double simd_min = run_min(x.data());
        const double simd_max = run_max(x.data());
        clear_simd_level();
        if (!close_enough(scalar_sum, simd_sum, 1e-12) ||
            !close_enough(scalar_min, simd_min, 1e-12) ||
            !close_enough(scalar_max, simd_max, 1e-12)) {
            std::fprintf(stderr,
                         "low precision reduction scalar/SIMD mismatch format=%s\n",
                         is_bf16 ? "bf16" : "f16");
            return false;
        }
        (void)to_float;
    }
    clear_simd_level();
    return true;
}

bool check_quantization_kernels() {
    const std::size_t sizes[] = {0, 1, 2, 3, 4, 5, 7, 8, 9, 17, 33};
    auto reference_quantize = [](double value, double scale,
                                 int qmax) -> std::int8_t {
        long long code = static_cast<long long>(std::llround(value / scale));
        if (code > qmax)
            code = qmax;
        if (code < -qmax)
            code = -qmax;
        return static_cast<std::int8_t>(code);
    };
    for (const char *level : {"scalar", "avx2"}) {
        set_simd_level(level);
        for (std::size_t count : sizes) {
            std::vector<float> values32(count);
            std::vector<double> values64(count);
            double expected_max = 0.0;
            for (std::size_t i = 0; i < count; ++i) {
                double value = static_cast<double>(
                    (static_cast<int>(i % 17) - 8) * 0.125);
                if (i == 0)
                    value = 100.0;
                if (i == 1)
                    value = -100.0;
                values32[i] = static_cast<float>(value);
                values64[i] = value;
                expected_max = std::max(
                    expected_max,
                    std::fabs(static_cast<double>(values32[i])));
            }
            if (!close_enough(tensor_simd_max_abs_f32(values32.data(), count),
                              expected_max, 1e-12) ||
                !close_enough(tensor_simd_max_abs_f64(values64.data(), count),
                              expected_max, 1e-12)) {
                std::fprintf(stderr,
                             "max_abs mismatch count=%zu level=%s\n", count,
                             level);
                clear_simd_level();
                return false;
            }
            const double scale = 0.25;
            const int qmax = 127;
            std::vector<std::int8_t> q32(count, 0);
            std::vector<std::int8_t> q64(count, 0);
            tensor_simd_quantize_i8_f32(values32.data(), q32.data(), count,
                                        scale, qmax);
            tensor_simd_quantize_i8_f64(values64.data(), q64.data(), count,
                                        scale, qmax);
            for (std::size_t i = 0; i < count; ++i) {
                const std::int8_t expected32 = reference_quantize(
                    static_cast<double>(values32[i]), scale, qmax);
                const std::int8_t expected64 =
                    reference_quantize(values64[i], scale, qmax);
                if (q32[i] != expected32 || q64[i] != expected64) {
                    std::fprintf(stderr,
                                 "quantize mismatch count=%zu level=%s i=%zu\n",
                                 count, level, i);
                    clear_simd_level();
                    return false;
                }
            }
        }

        const std::size_t outer = 3;
        for (std::size_t axis : sizes) {
            const std::size_t total = outer * axis;
            std::vector<float> values32(total);
            std::vector<double> values64(total);
            for (std::size_t i = 0; i < total; ++i)
                values32[i] = static_cast<float>(
                    (static_cast<int>(i % 19) - 9) * 0.125);
            for (std::size_t i = 0; i < total; ++i)
                values64[i] = static_cast<double>(values32[i]);
            std::vector<double> maximum32(axis, 0.0);
            std::vector<double> maximum64(axis, 0.0);
            tensor_simd_max_abs_axis_f32(values32.data(), outer, axis,
                                         maximum32.data());
            tensor_simd_max_abs_axis_f64(values64.data(), outer, axis,
                                         maximum64.data());
            std::vector<double> scales(axis, 1.0);
            const int qmax = 127;
            for (std::size_t j = 0; j < axis; ++j) {
                double expected = 0.0;
                for (std::size_t o = 0; o < outer; ++o)
                    expected = std::max(
                        expected,
                        std::fabs(static_cast<double>(
                            values32[o * axis + j])));
                if (!close_enough(maximum32[j], expected, 1e-12) ||
                    !close_enough(maximum64[j], expected, 1e-12)) {
                    std::fprintf(
                        stderr,
                        "axis max_abs mismatch axis=%zu level=%s j=%zu\n",
                        axis, level, j);
                    clear_simd_level();
                    return false;
                }
                scales[j] = expected == 0.0
                                ? 1.0
                                : expected / static_cast<double>(qmax);
            }
            std::vector<std::int8_t> q32(total, 0);
            std::vector<std::int8_t> q64(total, 0);
            tensor_simd_quantize_i8_axis_f32(
                values32.data(), q32.data(), outer, axis, scales.data(), qmax);
            tensor_simd_quantize_i8_axis_f64(
                values64.data(), q64.data(), outer, axis, scales.data(), qmax);
            for (std::size_t o = 0; o < outer; ++o) {
                for (std::size_t j = 0; j < axis; ++j) {
                    const std::size_t index = o * axis + j;
                    const std::int8_t expected32 = reference_quantize(
                        static_cast<double>(values32[index]), scales[j], qmax);
                    const std::int8_t expected64 =
                        reference_quantize(values64[index], scales[j], qmax);
                    if (q32[index] != expected32 ||
                        q64[index] != expected64) {
                        std::fprintf(
                            stderr,
                            "axis quantize mismatch axis=%zu level=%s\n",
                            axis, level);
                        clear_simd_level();
                        return false;
                    }
                }
            }
        }

        for (std::size_t count : sizes) {
            std::vector<std::int8_t> values8(count);
            std::vector<std::int32_t> values32(count);
            for (std::size_t i = 0; i < count; ++i) {
                values8[i] = static_cast<std::int8_t>(
                    static_cast<int>(i % 255) - 127);
                values32[i] =
                    static_cast<std::int32_t>(i * 37 % 2001) - 1000;
            }
            const double scale = 0.375;
            std::vector<float> f32(count, 0.0f);
            std::vector<double> f64(count, 0.0);
            tensor_simd_dequantize_i8_f32(values8.data(), f32.data(), count,
                                          scale);
            for (std::size_t i = 0; i < count; ++i) {
                const double expected =
                    static_cast<double>(values8[i]) * scale;
                if (!close_enough(static_cast<double>(f32[i]),
                                  static_cast<double>(
                                      static_cast<float>(expected)),
                                  1e-12)) {
                    std::fprintf(stderr,
                                 "dequantize i8 f32 mismatch count=%zu level=%s\n",
                                 count, level);
                    clear_simd_level();
                    return false;
                }
            }
            tensor_simd_dequantize_i8_f64(values8.data(), f64.data(), count,
                                          scale);
            for (std::size_t i = 0; i < count; ++i) {
                const double expected =
                    static_cast<double>(values8[i]) * scale;
                if (!close_enough(f64[i], expected, 1e-12)) {
                    std::fprintf(stderr,
                                 "dequantize i8 f64 mismatch count=%zu level=%s\n",
                                 count, level);
                    clear_simd_level();
                    return false;
                }
            }
            tensor_simd_dequantize_i32_f32(values32.data(), f32.data(), count,
                                           scale);
            for (std::size_t i = 0; i < count; ++i) {
                const double expected =
                    static_cast<double>(values32[i]) * scale;
                if (!close_enough(static_cast<double>(f32[i]),
                                  static_cast<double>(
                                      static_cast<float>(expected)),
                                  1e-12)) {
                    std::fprintf(stderr,
                                 "dequantize i32 f32 mismatch count=%zu level=%s\n",
                                 count, level);
                    clear_simd_level();
                    return false;
                }
            }
            tensor_simd_dequantize_i32_f64(values32.data(), f64.data(), count,
                                           scale);
            for (std::size_t i = 0; i < count; ++i) {
                const double expected =
                    static_cast<double>(values32[i]) * scale;
                if (!close_enough(f64[i], expected, 1e-12)) {
                    std::fprintf(stderr,
                                 "dequantize i32 f64 mismatch count=%zu level=%s\n",
                                 count, level);
                    clear_simd_level();
                    return false;
                }
            }
        }

        const std::size_t outer4 = 4;
        const std::size_t axis = 13;
        std::vector<double> scales(axis);
        for (std::size_t j = 0; j < axis; ++j)
            scales[j] = 0.125 + static_cast<double>(j % 5) * 0.25;
        std::vector<float> axis_i8_f32(outer4 * axis, 0.0f);
        std::vector<double> axis_i8_f64(outer4 * axis, 0.0);
        std::vector<float> axis_i32_f32(outer4 * axis, 0.0f);
        std::vector<double> axis_i32_f64(outer4 * axis, 0.0);
        std::vector<std::int8_t> axis_i8(outer4 * axis);
        std::vector<std::int32_t> axis_i32(outer4 * axis);
        for (std::size_t i = 0; i < outer4 * axis; ++i) {
            axis_i8[i] = static_cast<std::int8_t>(
                static_cast<int>(i % 255) - 127);
            axis_i32[i] =
                static_cast<std::int32_t>(i * 29 % 2001) - 1000;
        }
        tensor_simd_dequantize_axis_i8_f32(
            axis_i8.data(), axis_i8_f32.data(), outer4, axis, scales.data());
        tensor_simd_dequantize_axis_i8_f64(
            axis_i8.data(), axis_i8_f64.data(), outer4, axis, scales.data());
        tensor_simd_dequantize_axis_i32_f32(
            axis_i32.data(), axis_i32_f32.data(), outer4, axis,
            scales.data());
        tensor_simd_dequantize_axis_i32_f64(
            axis_i32.data(), axis_i32_f64.data(), outer4, axis,
            scales.data());
        for (std::size_t o = 0; o < outer4; ++o) {
            for (std::size_t j = 0; j < axis; ++j) {
                const std::size_t index = o * axis + j;
                const double expected8 =
                    static_cast<double>(axis_i8[index]) * scales[j];
                const double expected32 =
                    static_cast<double>(axis_i32[index]) * scales[j];
                if (!close_enough(axis_i8_f64[index], expected8, 1e-12) ||
                    !close_enough(
                        static_cast<double>(axis_i8_f32[index]),
                        static_cast<double>(static_cast<float>(expected8)),
                        1e-12) ||
                    !close_enough(axis_i32_f64[index], expected32, 1e-12) ||
                    !close_enough(
                        static_cast<double>(axis_i32_f32[index]),
                        static_cast<double>(static_cast<float>(expected32)),
                        1e-12)) {
                    std::fprintf(stderr,
                                 "axis dequantize mismatch level=%s\n",
                                 level);
                    clear_simd_level();
                    return false;
                }
            }
        }

        std::vector<std::int32_t> product(outer4 * axis);
        for (std::size_t i = 0; i < product.size(); ++i)
            product[i] = static_cast<std::int32_t>(i * 17 % 513) - 256;
        std::vector<double> bias(axis);
        for (std::size_t j = 0; j < axis; ++j)
            bias[j] = 0.25 + static_cast<double>(j % 3) * 0.5;
        for (bool has_bias : {false, true}) {
            std::vector<float> out32(product.size(), 0.0f);
            std::vector<double> out64(product.size(), 0.0);
            const double scale = 0.5;
            const std::size_t row = 2;
            tensor_simd_scale_bias_i32_f32(
                product.data(), out32.data(), row * axis, scale, 0.75,
                has_bias);
            tensor_simd_scale_bias_i32_f64(
                product.data(), out64.data(), row * axis, scale, 0.75,
                has_bias);
            for (std::size_t i = 0; i < row * axis; ++i) {
                double expected = static_cast<double>(product[i]) * scale;
                if (has_bias)
                    expected += 0.75;
                if (!close_enough(out64[i], expected, 1e-12) ||
                    !close_enough(static_cast<double>(out32[i]),
                                  static_cast<double>(
                                      static_cast<float>(expected)),
                                  1e-12)) {
                    std::fprintf(stderr,
                                 "scale_bias flat mismatch level=%s\n", level);
                    clear_simd_level();
                    return false;
                }
            }
            tensor_simd_scale_bias_i32_cols_f32(
                product.data(), out32.data(), outer4, axis, scales.data(),
                has_bias ? bias.data() : nullptr);
            tensor_simd_scale_bias_i32_cols_f64(
                product.data(), out64.data(), outer4, axis, scales.data(),
                has_bias ? bias.data() : nullptr);
            for (std::size_t o = 0; o < outer4; ++o) {
                for (std::size_t j = 0; j < axis; ++j) {
                    const std::size_t index = o * axis + j;
                    double expected =
                        static_cast<double>(product[index]) * scales[j];
                    if (has_bias)
                        expected += bias[j];
                    if (!close_enough(out64[index], expected, 1e-12) ||
                        !close_enough(
                            static_cast<double>(out32[index]),
                            static_cast<double>(
                                static_cast<float>(expected)),
                            1e-12)) {
                        std::fprintf(
                            stderr,
                            "scale_bias cols mismatch level=%s\n", level);
                        clear_simd_level();
                        return false;
                    }
                }
            }
        }

    const std::size_t fused_m = 3;
    const std::size_t fused_k = 9;
    const std::size_t fused_n = 41;
    std::vector<std::int8_t> fused_a(fused_m * fused_k);
    std::vector<std::int8_t> fused_b(fused_k * fused_n);
    for (std::size_t i = 0; i < fused_a.size(); ++i)
        fused_a[i] = static_cast<std::int8_t>(
            static_cast<int>(i * 13 % 31) - 15);
    for (std::size_t i = 0; i < fused_b.size(); ++i)
        fused_b[i] = static_cast<std::int8_t>(
            static_cast<int>(i * 17 % 41) - 20);
    for (bool column_scale : {false, true}) {
        const std::size_t scale_len = column_scale ? fused_n : fused_m;
        std::vector<double> fused_scales(scale_len);
        std::vector<double> fused_bias(scale_len);
        for (std::size_t i = 0; i < scale_len; ++i) {
            fused_scales[i] = 0.125 + static_cast<double>(i % 5) * 0.25;
            fused_bias[i] = -0.5 + static_cast<double>(i % 3) * 0.75;
        }
        for (bool has_bias : {false, true}) {
            std::vector<float> fused_f32(fused_m * fused_n, 0.0f);
            std::vector<double> fused_f64(fused_m * fused_n, 0.0);
            const double *bias_ptr =
                has_bias ? fused_bias.data() : nullptr;
            tensor_simd_matmul_i8_scaled_f32(
                fused_a.data(), fused_b.data(), fused_f32.data(), fused_m,
                fused_k, fused_n, fused_scales.data(), bias_ptr,
                column_scale);
            tensor_simd_matmul_i8_scaled_f64(
                fused_a.data(), fused_b.data(), fused_f64.data(), fused_m,
                fused_k, fused_n, fused_scales.data(), bias_ptr,
                column_scale);
            for (std::size_t i = 0; i < fused_m; ++i) {
                for (std::size_t j = 0; j < fused_n; ++j) {
                    std::int32_t sum = 0;
                    for (std::size_t p = 0; p < fused_k; ++p)
                        sum += static_cast<std::int32_t>(
                                   fused_a[i * fused_k + p]) *
                               static_cast<std::int32_t>(
                                   fused_b[p * fused_n + j]);
                    const std::size_t axis_index = column_scale ? j : i;
                    double expected =
                        static_cast<double>(sum) * fused_scales[axis_index];
                    if (has_bias)
                        expected += fused_bias[axis_index];
                    const std::size_t index = i * fused_n + j;
                    if (!close_enough(fused_f64[index], expected, 1e-12) ||
                        !close_enough(
                            static_cast<double>(fused_f32[index]),
                            static_cast<double>(
                                static_cast<float>(expected)),
                            1e-12)) {
                        std::fprintf(
                            stderr,
                            "matmul_i8_scaled mismatch level=%s "
                            "column=%d bias=%d i=%zu j=%zu\n",
                            level, column_scale ? 1 : 0,
                            has_bias ? 1 : 0, i, j);
                        clear_simd_level();
                        return false;
                    }
                }
            }
        }
    }
    }
    clear_simd_level();
    return true;
}

bool check_depthwise_conv_kernels() {
    struct Config {
        std::size_t batches;
        std::size_t channels;
        std::size_t height;
        std::size_t width;
        std::size_t kernel_h;
        std::size_t kernel_w;
        std::size_t padding;
        std::size_t dilation;
        std::size_t out_h;
        std::size_t out_w;
    };
    const Config configs[] = {
        {2, 3, 4, 17, 2, 2, 0, 1, 3, 16},
        {1, 4, 5, 13, 2, 3, 1, 2, 5, 11},
    };
    for (const char *level : {"scalar", "avx2"}) {
        set_simd_level(level);
        for (const Config &cfg : configs) {
            const std::size_t kernel_flat = cfg.kernel_h * cfg.kernel_w;
            const std::size_t count =
                cfg.batches * cfg.channels * cfg.out_h * cfg.out_w;
            std::vector<std::int8_t> x(
                cfg.batches * cfg.channels * cfg.height * cfg.width);
            std::vector<std::int8_t> weight(cfg.channels * kernel_flat);
            for (std::size_t i = 0; i < x.size(); ++i)
                x[i] = static_cast<std::int8_t>(
                    static_cast<int>(i * 13 % 31) - 15);
            for (std::size_t i = 0; i < weight.size(); ++i)
                weight[i] = static_cast<std::int8_t>(
                    static_cast<int>(i * 17 % 19) - 9);
            std::vector<double> scales(cfg.channels);
            std::vector<double> bias(cfg.channels);
            for (std::size_t c = 0; c < cfg.channels; ++c) {
                scales[c] = 0.25 + static_cast<double>(c) * 0.125;
                bias[c] = -0.5 + static_cast<double>(c) * 0.25;
            }
            for (bool has_bias : {false, true}) {
                std::vector<float> out32(count, 0.0f);
                std::vector<double> out64(count, 0.0);
                const double *bias_ptr = has_bias ? bias.data() : nullptr;
                tensor_simd_depthwise_conv_i8_scaled_f32(
                    x.data(), weight.data(), out32.data(), cfg.batches,
                    cfg.channels, cfg.height, cfg.width, cfg.kernel_h,
                    cfg.kernel_w, cfg.padding, cfg.dilation, cfg.out_h,
                    cfg.out_w, scales.data(), bias_ptr);
                tensor_simd_depthwise_conv_i8_scaled_f64(
                    x.data(), weight.data(), out64.data(), cfg.batches,
                    cfg.channels, cfg.height, cfg.width, cfg.kernel_h,
                    cfg.kernel_w, cfg.padding, cfg.dilation, cfg.out_h,
                    cfg.out_w, scales.data(), bias_ptr);
                for (std::size_t n = 0; n < cfg.batches; ++n) {
                    for (std::size_t c = 0; c < cfg.channels; ++c) {
                        for (std::size_t oh = 0; oh < cfg.out_h; ++oh) {
                            for (std::size_t ow = 0; ow < cfg.out_w; ++ow) {
                                std::int32_t sum = 0;
                                for (std::size_t kh = 0; kh < cfg.kernel_h;
                                     ++kh) {
                                    const long long ih =
                                        static_cast<long long>(oh) +
                                        static_cast<long long>(kh *
                                            cfg.dilation) -
                                        static_cast<long long>(cfg.padding);
                                    if (ih < 0 ||
                                        static_cast<std::size_t>(ih) >=
                                            cfg.height)
                                        continue;
                                    for (std::size_t kw = 0;
                                         kw < cfg.kernel_w; ++kw) {
                                        const long long iw =
                                            static_cast<long long>(ow) +
                                            static_cast<long long>(kw *
                                                cfg.dilation) -
                                            static_cast<long long>(
                                                cfg.padding);
                                        if (iw < 0 ||
                                            static_cast<std::size_t>(iw) >=
                                                cfg.width)
                                            continue;
                                        const std::size_t x_idx =
                                            ((n * cfg.channels + c) *
                                                 cfg.height +
                                             static_cast<std::size_t>(ih)) *
                                                cfg.width +
                                            static_cast<std::size_t>(iw);
                                        sum += static_cast<std::int32_t>(
                                                   x[x_idx]) *
                                               static_cast<std::int32_t>(
                                                   weight[c * kernel_flat +
                                                          kh * cfg.kernel_w +
                                                          kw]);
                                    }
                                }
                                double expected =
                                    static_cast<double>(sum) * scales[c];
                                if (has_bias)
                                    expected += bias[c];
                                const std::size_t out_idx =
                                    ((n * cfg.channels + c) * cfg.out_h +
                                     oh) *
                                        cfg.out_w +
                                    ow;
                                if (!close_enough(out64[out_idx], expected,
                                                  1e-12) ||
                                    !close_enough(
                                        static_cast<double>(out32[out_idx]),
                                        static_cast<double>(
                                            static_cast<float>(expected)),
                                        1e-12)) {
                                    std::fprintf(
                                        stderr,
                                        "depthwise conv mismatch level=%s "
                                        "bias=%d n=%zu c=%zu oh=%zu ow=%zu\n",
                                        level, has_bias ? 1 : 0, n, c, oh,
                                        ow);
                                    clear_simd_level();
                                    return false;
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    clear_simd_level();
    return true;
}

bool check_unsigned_kernels() {
    const std::size_t sizes[] = {0, 1, 7, 8, 15, 16, 17, 31, 32, 33, 64, 101};
    for (std::size_t count : sizes) {
        std::vector<std::uint8_t> u8(count);
        std::vector<std::uint16_t> u16(count);
        std::vector<std::uint32_t> u32(count);
        for (std::size_t i = 0; i < count; ++i) {
            u8[i] = static_cast<std::uint8_t>((i * 37 + 11) & 0xFF);
            u16[i] = static_cast<std::uint16_t>((i * 4099 + 12345) & 0xFFFF);
            u32[i] = static_cast<std::uint32_t>(i * 2654435761u + 7u);
        }
        auto sum = [](const auto &values) {
            std::uint64_t total = 0;
            for (auto value : values)
                total += value;
            return total;
        };
        auto minimum = [](const auto &values) {
            if (values.empty())
                return std::uint64_t(0);
            std::uint64_t best = values[0];
            for (auto value : values)
                best = std::min<std::uint64_t>(best, value);
            return best;
        };
        auto maximum = [](const auto &values) {
            if (values.empty())
                return std::uint64_t(0);
            std::uint64_t best = values[0];
            for (auto value : values)
                best = std::max<std::uint64_t>(best, value);
            return best;
        };
        if (tensor_simd_sum_u8(u8.data(), count) != sum(u8) ||
            tensor_simd_sum_u16(u16.data(), count) != sum(u16) ||
            tensor_simd_sum_u32(u32.data(), count) != sum(u32) ||
            tensor_simd_min_u8(u8.data(), count) != minimum(u8) ||
            tensor_simd_min_u16(u16.data(), count) != minimum(u16) ||
            tensor_simd_min_u32(u32.data(), count) != minimum(u32) ||
            tensor_simd_max_u8(u8.data(), count) != maximum(u8) ||
            tensor_simd_max_u16(u16.data(), count) != maximum(u16) ||
            tensor_simd_max_u32(u32.data(), count) != maximum(u32)) {
            std::fprintf(stderr, "unsigned reduction mismatch count=%zu\n",
                         count);
            return false;
        }
    }

    const std::size_t m = 3;
    const std::size_t k = 9;
    const std::size_t n = 35;
    std::vector<std::uint8_t> a(m * k);
    std::vector<std::uint8_t> b(k * n);
    for (std::size_t i = 0; i < a.size(); ++i)
        a[i] = static_cast<std::uint8_t>((i * 13 + 5) & 0xFF);
    for (std::size_t i = 0; i < b.size(); ++i)
        b[i] = static_cast<std::uint8_t>((i * 29 + 3) & 0xFF);
    std::vector<std::int32_t> expected(m * n, 0);
    for (std::size_t i = 0; i < m; ++i)
        for (std::size_t j = 0; j < n; ++j) {
            std::int32_t total = 0;
            for (std::size_t p = 0; p < k; ++p)
                total += static_cast<std::int32_t>(a[i * k + p]) *
                         static_cast<std::int32_t>(b[p * n + j]);
            expected[i * n + j] = total;
        }
    for (const char *level : {"scalar", "avx2"}) {
#if defined(_WIN32)
        _putenv_s("SKI_SIMD_LEVEL", level);
#else
        setenv("SKI_SIMD_LEVEL", level, 1);
#endif
        std::vector<std::int32_t> actual(m * n, 0);
        tensor_simd_matmul_u8(a.data(), b.data(), actual.data(), m, k, n);
        if (actual != expected) {
            std::fprintf(stderr, "u8 matmul mismatch level=%s\n", level);
            return false;
        }
    }
#if defined(_WIN32)
    _putenv_s("SKI_SIMD_LEVEL", "");
#else
    unsetenv("SKI_SIMD_LEVEL");
#endif
    return true;
}

bool check_integer_elementwise_kernels() {
    const std::size_t sizes[] = {0, 1, 7, 8, 9, 15, 16, 17, 31, 32, 33, 65};
    const tensor_binary_kind ops[] = {TENSOR_ADD, TENSOR_SUB, TENSOR_MUL};
    for (const char *level : {"scalar", "avx2"}) {
        set_simd_level(level);
        for (std::size_t count : sizes) {
            std::vector<std::int8_t> i8_left(count);
            std::vector<std::int8_t> i8_right(count);
            std::vector<std::uint8_t> u8_left(count);
            std::vector<std::uint8_t> u8_right(count);
            for (std::size_t i = 0; i < count; ++i) {
                i8_left[i] = static_cast<std::int8_t>(
                    static_cast<int>(i % 17) - 8);
                i8_right[i] = static_cast<std::int8_t>(
                    static_cast<int>(i % 11) - 5);
                u8_left[i] = static_cast<std::uint8_t>(i % 13 + 4);
                u8_right[i] = static_cast<std::uint8_t>(i % 4);
            }
            for (tensor_binary_kind op : ops) {
                auto apply = [op](int left, int right) {
                    if (op == TENSOR_ADD)
                        return left + right;
                    if (op == TENSOR_SUB)
                        return left - right;
                    return left * right;
                };
                std::vector<std::int8_t> i8_out(count, 0x5a);
                std::vector<std::uint8_t> u8_out(count, 0x5a);
                if (!tensor_simd_binary_i8(
                        i8_left.data(), i8_right.data(), i8_out.data(),
                        count, static_cast<int>(op)) ||
                    !tensor_simd_binary_u8(
                        u8_left.data(), u8_right.data(), u8_out.data(),
                        count, static_cast<int>(op))) {
                    std::fprintf(stderr,
                                 "integer elementwise overflow count=%zu "
                                 "op=%d level=%s\n",
                                 count, static_cast<int>(op), level);
                    clear_simd_level();
                    return false;
                }
                for (std::size_t i = 0; i < count; ++i) {
                    const int i8_expected =
                        apply(i8_left[i], i8_right[i]);
                    const int u8_expected =
                        apply(u8_left[i], u8_right[i]);
                    if (i8_out[i] != static_cast<std::int8_t>(i8_expected) ||
                        u8_out[i] !=
                            static_cast<std::uint8_t>(u8_expected)) {
                        std::fprintf(
                            stderr,
                            "integer elementwise mismatch count=%zu op=%d "
                            "level=%s i=%zu\n",
                            count, static_cast<int>(op), level, i);
                        clear_simd_level();
                        return false;
                    }
                }
            }
        }

        const std::size_t overflow_positions[] = {0, 1, 7, 8, 9, 15, 16};
        for (std::size_t count : {1u, 8u, 9u, 17u}) {
            for (std::size_t position : overflow_positions) {
                if (position >= count)
                    continue;
                std::vector<std::int8_t> i8_left(count, 0);
                std::vector<std::int8_t> i8_right(count, 0);
                std::vector<std::int8_t> i8_out(count, 0);
                std::vector<std::uint8_t> u8_left(count, 0);
                std::vector<std::uint8_t> u8_right(count, 0);
                std::vector<std::uint8_t> u8_out(count, 0);
                for (tensor_binary_kind op : ops) {
                    std::fill(i8_left.begin(), i8_left.end(), 0);
                    std::fill(i8_right.begin(), i8_right.end(), 0);
                    std::fill(u8_left.begin(), u8_left.end(), 0);
                    std::fill(u8_right.begin(), u8_right.end(), 0);
                    if (op == TENSOR_ADD) {
                        i8_left[position] = 127;
                        i8_right[position] = 1;
                        u8_left[position] = 255;
                        u8_right[position] = 1;
                    } else if (op == TENSOR_SUB) {
                        i8_left[position] = -128;
                        i8_right[position] = 1;
                        u8_left[position] = 0;
                        u8_right[position] = 1;
                    } else {
                        i8_left[position] = -128;
                        i8_right[position] = -1;
                        u8_left[position] = 16;
                        u8_right[position] = 16;
                    }
                    if (tensor_simd_binary_i8(
                            i8_left.data(), i8_right.data(), i8_out.data(),
                            count, static_cast<int>(op)) ||
                        tensor_simd_binary_u8(
                            u8_left.data(), u8_right.data(), u8_out.data(),
                            count, static_cast<int>(op))) {
                        std::fprintf(
                            stderr,
                            "integer elementwise missed overflow count=%zu "
                            "op=%d position=%zu level=%s\n",
                            count, static_cast<int>(op), position, level);
                        clear_simd_level();
                        return false;
                    }
                }
            }
        }
    }
    clear_simd_level();
    return true;
}

bool check_integer_scale_kernels() {
    const std::size_t sizes[] = {0, 1, 7, 8, 9, 15, 16, 17, 31, 32, 33, 65};
    const std::int64_t factors[] = {-3, -1, 0, 1, 2, 7,
                                    16777216, 8421505};
    for (const char *level : {"scalar", "avx2"}) {
        set_simd_level(level);
        for (std::size_t count : sizes) {
            std::vector<std::int8_t> i8(count);
            std::vector<std::uint8_t> u8(count);
            for (std::size_t i = 0; i < count; ++i) {
                i8[i] = static_cast<std::int8_t>(
                    static_cast<int>(i % 17) - 8);
                u8[i] = static_cast<std::uint8_t>(i % 13);
            }
            for (std::int64_t factor : factors) {
                auto run = [&](const auto &input, auto &output,
                               int minimum, int maximum,
                               auto invoke) -> bool {
                    std::vector<int> expected(count, 0);
                    bool expected_ok = true;
                    for (std::size_t i = 0; i < count; ++i) {
                        const std::int64_t product =
                            static_cast<std::int64_t>(input[i]) * factor;
                        if (product < minimum || product > maximum) {
                            expected_ok = false;
                            break;
                        }
                        expected[i] = static_cast<int>(product);
                    }
                    const bool actual_ok = invoke(output.data());
                    if (actual_ok != expected_ok) {
                        std::fprintf(
                            stderr,
                            "integer scale overflow mismatch level=%s "
                            "factor=%lld count=%zu\n",
                            level, static_cast<long long>(factor), count);
                        return false;
                    }
                    if (expected_ok) {
                        for (std::size_t i = 0; i < count; ++i) {
                            if (static_cast<int>(output[i]) != expected[i]) {
                                std::fprintf(
                                    stderr,
                                    "integer scale mismatch level=%s "
                                    "factor=%lld count=%zu i=%zu\n",
                                    level,
                                    static_cast<long long>(factor), count,
                                    i);
                                return false;
                            }
                        }
                    }
                    return true;
                };
                std::vector<std::int8_t> i8_out(count, 0);
                std::vector<std::uint8_t> u8_out(count, 0);
                if (!run(i8, i8_out, -128, 127,
                         [&](std::int8_t *out) {
                             return tensor_simd_scale_i8(
                                 i8.data(), out, count, factor);
                         }) ||
                    !run(u8, u8_out, 0, 255,
                         [&](std::uint8_t *out) {
                             return tensor_simd_scale_u8(
                                 u8.data(), out, count, factor);
                         })) {
                    clear_simd_level();
                    return false;
                }
            }
            std::vector<std::int8_t> i8_zero(count, 0);
            std::vector<std::uint8_t> u8_zero(count, 0);
            std::vector<std::int8_t> i8_zero_out(count, 1);
            std::vector<std::uint8_t> u8_zero_out(count, 1);
            const std::int64_t huge =
                std::numeric_limits<std::int64_t>::max();
            if (!tensor_simd_scale_i8(
                    i8_zero.data(), i8_zero_out.data(), count, huge) ||
                !tensor_simd_scale_u8(
                    u8_zero.data(), u8_zero_out.data(), count, huge)) {
                std::fprintf(stderr,
                             "integer scale zero huge mismatch level=%s\n",
                             level);
                clear_simd_level();
                return false;
            }
            for (std::size_t i = 0; i < count; ++i) {
                if (i8_zero_out[i] != 0 || u8_zero_out[i] != 0) {
                    std::fprintf(
                        stderr,
                        "integer scale zero huge value mismatch level=%s\n",
                        level);
                    clear_simd_level();
                    return false;
                }
            }
        }
    }
    clear_simd_level();
    return true;
}

bool check_thread_config() {
    const int maximum = ski::tensor_parallel::physical_cores();
    if (maximum < 1)
        return false;
    const int initial = ski::tensor_parallel::threads();
    if (initial < 1 || initial > maximum)
        return false;
    ski::tensor_parallel::set_threads(1);
    if (ski::tensor_parallel::threads() != 1) {
        ski::tensor_parallel::set_threads(0);
        return false;
    }
    ski::tensor_parallel::set_threads(maximum + 100);
    if (ski::tensor_parallel::threads() != maximum) {
        ski::tensor_parallel::set_threads(0);
        return false;
    }
    ski::tensor_parallel::set_threads(0);
    return true;
}

bool check_parallel_matmul() {
    const std::size_t m = 257;
    const std::size_t k = 129;
    const std::size_t n = 131;
    std::vector<float> a32(m * k);
    std::vector<float> b32(k * n);
    std::vector<double> a64(m * k);
    std::vector<double> b64(k * n);
    for (std::size_t i = 0; i < a32.size(); ++i) {
        a32[i] = (float)((int)(i % 29) - 14) * 0.25f;
        a64[i] = (double)((int)(i % 29) - 14) * 0.25;
    }
    for (std::size_t i = 0; i < b32.size(); ++i) {
        b32[i] = (float)((int)(i % 23) - 11) * 0.125f;
        b64[i] = (double)((int)(i % 23) - 11) * 0.125;
    }
    std::vector<float> reference32(m * n, 0.0f);
    std::vector<double> reference64(m * n, 0.0);
    std::vector<std::int8_t> left_i8(m * k);
    std::vector<std::int8_t> right_i8(k * n);
    for (std::size_t i = 0; i < left_i8.size(); ++i)
        left_i8[i] = (std::int8_t)((int)(i % 31) - 15);
    for (std::size_t i = 0; i < right_i8.size(); ++i)
        right_i8[i] = (std::int8_t)((int)(i % 17) - 8);
    std::vector<std::uint8_t> left_u8(m * k);
    std::vector<std::uint8_t> right_u8(k * n);
    for (std::size_t i = 0; i < left_u8.size(); ++i)
        left_u8[i] = (std::uint8_t)((i * 7 + 3) & 0xFF);
    for (std::size_t i = 0; i < right_u8.size(); ++i)
        right_u8[i] = (std::uint8_t)((i * 11 + 5) & 0xFF);
    std::vector<std::int32_t> reference_u8(m * n, 0);
    std::vector<std::int32_t> reference_i8(m * n, 0);
    ski::tensor_parallel::set_threads(1);
    tensor_simd_matmul_f32(a32.data(), b32.data(), reference32.data(), m, k,
                           n);
    tensor_simd_matmul_f64(a64.data(), b64.data(), reference64.data(), m, k,
                           n);
    tensor_simd_matmul_i8(left_i8.data(), right_i8.data(),
                          reference_i8.data(), m, k, n);
    tensor_simd_matmul_u8(left_u8.data(), right_u8.data(),
                          reference_u8.data(), m, k, n);
    for (int threads : {2, 4, 8}) {
        ski::tensor_parallel::set_threads(threads);
        std::vector<float> actual32(m * n, 0.0f);
        std::vector<double> actual64(m * n, 0.0);
        std::vector<std::int32_t> actual_i8(m * n, 0);
        std::vector<std::int32_t> actual_u8(m * n, 0);
        tensor_simd_matmul_f32(a32.data(), b32.data(), actual32.data(), m, k,
                               n);
        tensor_simd_matmul_f64(a64.data(), b64.data(), actual64.data(), m, k,
                               n);
        tensor_simd_matmul_i8(left_i8.data(), right_i8.data(),
                              actual_i8.data(), m, k, n);
        tensor_simd_matmul_u8(left_u8.data(), right_u8.data(),
                              actual_u8.data(), m, k, n);
        if (actual32 != reference32 || actual64 != reference64 ||
            actual_i8 != reference_i8 || actual_u8 != reference_u8) {
            std::fprintf(stderr,
                         "parallel matmul mismatch threads=%d\n", threads);
            ski::tensor_parallel::set_threads(0);
            return false;
        }
    }
    /* Single output row: columns are split instead. */
    const std::size_t gk = 8;
    const std::size_t gn = 131072;
    std::vector<double> ga(gk);
    std::vector<double> gb(gk * gn);
    for (std::size_t i = 0; i < ga.size(); ++i)
        ga[i] = (double)((int)(i % 13) - 6) * 0.5;
    for (std::size_t i = 0; i < gb.size(); ++i)
        gb[i] = (double)((int)(i % 17) - 8) * 0.25;
    std::vector<double> gemv_reference(gn, 0.0);
    ski::tensor_parallel::set_threads(1);
    tensor_simd_matmul_f64(ga.data(), gb.data(), gemv_reference.data(), 1, gk,
                           gn);
    for (int threads : {2, 4, 8}) {
        ski::tensor_parallel::set_threads(threads);
        std::vector<double> gemv_actual(gn, 0.0);
        tensor_simd_matmul_f64(ga.data(), gb.data(), gemv_actual.data(), 1,
                               gk, gn);
        if (gemv_actual != gemv_reference) {
            std::fprintf(stderr, "gemv mismatch threads=%d\n", threads);
            ski::tensor_parallel::set_threads(0);
            return false;
        }
    }
    ski::tensor_parallel::set_threads(0);
    return true;
}

bool check_unary_kernels() {
    const std::size_t sizes[] = {0, 1, 7, 8, 9, 15, 16, 17, 33};
    for (const char *level : {"scalar", "avx2"}) {
        set_simd_level(level);
        for (std::size_t count : sizes) {
            std::vector<float> in32(count);
            std::vector<double> in64(count);
            for (std::size_t i = 0; i < count; ++i) {
                in32[i] = static_cast<float>(i + 1) * 0.5f;
                in64[i] = static_cast<double>(i + 1) * 0.5;
            }
            std::vector<float> abs32(count, 0.0f);
            std::vector<float> sqrt32(count, 0.0f);
            std::vector<double> abs64(count, 0.0);
            std::vector<double> sqrt64(count, 0.0);
            tensor_simd_unary_f32(in32.data(), abs32.data(), count,
                                  (int)TENSOR_UNARY_ABS);
            tensor_simd_unary_f32(in32.data(), sqrt32.data(), count,
                                  (int)TENSOR_UNARY_SQRT);
            tensor_simd_unary_f64(in64.data(), abs64.data(), count,
                                  (int)TENSOR_UNARY_ABS);
            tensor_simd_unary_f64(in64.data(), sqrt64.data(), count,
                                  (int)TENSOR_UNARY_SQRT);
            std::vector<float> clamp32(count, 0.0f);
            std::vector<double> clamp64(count, 0.0);
            tensor_simd_clamp_f32(in32.data(), clamp32.data(), count, true,
                                  -2.0f, true, 4.0f);
            tensor_simd_clamp_f64(in64.data(), clamp64.data(), count, true,
                                  -2.0, true, 4.0);
            std::vector<float> tanh32(count, 0.0f);
            std::vector<double> tanh64(count, 0.0);
            std::vector<float> sin32(count, 0.0f);
            std::vector<double> sin64(count, 0.0);
            std::vector<float> cos32(count, 0.0f);
            std::vector<double> cos64(count, 0.0);
            tensor_simd_tanh_f32(in32.data(), tanh32.data(), count);
            tensor_simd_tanh_f64(in64.data(), tanh64.data(), count);
            tensor_simd_sin_f32(in32.data(), sin32.data(), count);
            tensor_simd_sin_f64(in64.data(), sin64.data(), count);
            tensor_simd_cos_f32(in32.data(), cos32.data(), count);
            tensor_simd_cos_f64(in64.data(), cos64.data(), count);
            std::vector<float> exp32(count, 0.0f);
            std::vector<float> log32(count, 0.0f);
            std::vector<double> exp64(count, 0.0);
            std::vector<double> log64(count, 0.0);
            tensor_simd_exp_f32(in32.data(), exp32.data(), count);
            tensor_simd_log_f32(in32.data(), log32.data(), count);
            tensor_simd_exp_f64(in64.data(), exp64.data(), count);
            tensor_simd_log_f64(in64.data(), log64.data(), count);
            auto nearly = [](double actual, double expected, double relative) {
                return std::fabs(actual - expected) <=
                       relative * (1.0 + std::fabs(expected));
            };
            for (std::size_t i = 0; i < count; ++i) {
                if (abs32[i] != std::fabs(in32[i]) ||
                    sqrt32[i] != std::sqrt(in32[i]) ||
                    abs64[i] != std::fabs(in64[i]) ||
                    sqrt64[i] != std::sqrt(in64[i]) ||
                    clamp32[i] != std::clamp(in32[i], -2.0f, 4.0f) ||
                    clamp64[i] != std::clamp(in64[i], -2.0, 4.0) ||
                    !nearly(exp32[i], std::exp((double)in32[i]), 1e-6) ||
                    !nearly(log32[i], std::log((double)in32[i]), 1e-6) ||
                    !nearly(exp64[i], std::exp(in64[i]), 1e-13) ||
                    !nearly(log64[i], std::log(in64[i]), 1e-13) ||
                    !nearly(tanh32[i], std::tanh((double)in32[i]), 1e-6) ||
                    !nearly(tanh64[i], std::tanh(in64[i]), 1e-13) ||
                    !nearly(sin32[i], std::sin((double)in32[i]), 1e-5) ||
                    !nearly(sin64[i], std::sin(in64[i]), 1e-12) ||
                    !nearly(cos32[i], std::cos((double)in32[i]), 1e-5) ||
                    !nearly(cos64[i], std::cos(in64[i]), 1e-12)) {
                    std::fprintf(
                        stderr,
                        "unary/clamp mismatch count=%zu level=%s i=%zu "
                        "in=(%.17g, %.17g) abs=(%.9g, %.17g) sqrt=(%.9g, "
                        "%.17g) clamp=(%.9g, %.17g) exp=(%.9g, %.17g) "
                        "log=(%.9g, %.17g)\n",
                        count, level, i, (double)in32[i], in64[i],
                        (double)abs32[i], abs64[i], (double)sqrt32[i],
                        sqrt64[i], (double)clamp32[i], clamp64[i],
                        (double)exp32[i], exp64[i], (double)log32[i],
                        log64[i]);
                    clear_simd_level();
                    return false;
                }
            }
        }
    }
    clear_simd_level();
    return true;
}

tensor_storage_ptr make_tensor(tensor_dtype dtype,
                               const std::vector<std::size_t> &shape,
                               const std::vector<double> &values);

bool close_math_value(double actual, double expected, double relative) {
    if (std::isnan(actual) || std::isnan(expected))
        return std::isnan(actual) && std::isnan(expected);
    if (std::isinf(actual) || std::isinf(expected))
        return actual == expected;
    if (actual == expected)
        return true;
    return std::fabs(actual - expected) <=
           relative * (1.0 + std::fabs(expected));
}

bool check_t2_kernels() {
    const std::size_t sizes[] = {0, 1, 3, 4, 7, 8, 9, 15, 16, 17, 33, 37};
    const double unary_base[] = {
        -2.5,      -1.5,      -0.5,      -0.0,      0.5,
        1.5,       2.5,       3.0,       8.0,       16.0,
        100.0,     -3.25,     7.0,       -7.0,      0.25,
        0.75,      -0.75,     4.0,       1.0,       2.0,
        -1.0,      -2.0,      0.1,       -0.1,      3.141592653589793,
        1e-3,      1e3,       0.49999997, -0.49999997, 9.0,
        25.0,      36.0,      1024.0,    -1024.0,   std::numeric_limits<double>::infinity(),
        -std::numeric_limits<double>::infinity(),
        std::numeric_limits<double>::quiet_NaN(),
    };
    const double binary_left[] = {
        -7.0,     7.0,      2.5,      -2.5,     0.5,
        1.5,      -1.5,     8.0,      -8.0,     0.0,
        3.0,      -3.0,     100.0,    -100.0,   0.25,
        std::numeric_limits<double>::infinity(),
        -std::numeric_limits<double>::infinity(),
        std::numeric_limits<double>::quiet_NaN(),
        4.0,      -4.0,     1.0,      2.0,      5.0,
        6.0,      7.0,      8.0,      9.0,      10.0,
        11.0,     12.0,     13.0,     14.0,     15.0,
        16.0,     17.0,     18.0,     19.0,
    };
    const double binary_right[] = {
        3.0,      3.0,      1.5,      -1.5,     2.0,
        -2.0,     0.5,      3.0,      3.0,      3.0,
        2.0,      -2.0,     7.0,      7.0,      0.75,
        2.0,      2.0,      2.0,      2.5,      -2.5,
        0.5,      0.5,      2.0,      2.0,      2.0,
        2.0,      2.0,      2.0,      2.0,      2.0,
        2.0,      2.0,      2.0,      2.0,      2.0,
        2.0,      2.0,      2.0,
    };
    const tensor_math_unary_op unary_ops[] = {
        TENSOR_MATH_FLOOR, TENSOR_MATH_CEIL, TENSOR_MATH_ROUND,
        TENSOR_MATH_TRUNC, TENSOR_MATH_SIGN, TENSOR_MATH_RECIPROCAL,
        TENSOR_MATH_RSQRT, TENSOR_MATH_EXP2, TENSOR_MATH_LOG2,
        TENSOR_MATH_LOG10,
    };
    const tensor_math_binary_op binary_ops[] = {
        TENSOR_MATH_MINIMUM, TENSOR_MATH_MAXIMUM, TENSOR_MATH_FMOD,
        TENSOR_MATH_REMAINDER,
    };
    auto unary_tolerance = [](tensor_math_unary_op op, bool is_f32) {
        if (op == TENSOR_MATH_FLOOR || op == TENSOR_MATH_CEIL ||
            op == TENSOR_MATH_ROUND || op == TENSOR_MATH_TRUNC ||
            op == TENSOR_MATH_SIGN)
            return 0.0;
        return is_f32 ? 1e-6 : 1e-13;
    };
    for (const char *level : {"scalar", "avx2"}) {
        set_simd_level(level);
        for (std::size_t count : sizes) {
            std::vector<float> in32(count);
            std::vector<double> in64(count);
            std::vector<float> bin32(count);
            std::vector<double> bin64(count);
            for (std::size_t i = 0; i < count; ++i) {
                in32[i] = static_cast<float>(unary_base[i % 37]);
                in64[i] = unary_base[i % 37];
                bin32[i] = static_cast<float>(binary_left[i % 37]);
                bin64[i] = binary_left[i % 37];
            }
            std::vector<float> other32(count);
            std::vector<double> other64(count);
            for (std::size_t i = 0; i < count; ++i) {
                other32[i] = static_cast<float>(binary_right[i % 37]);
                other64[i] = binary_right[i % 37];
            }
            auto compare = [&](auto &&get_scalar, auto &&get_simd,
                               double tolerance, const char *kind,
                               std::size_t op) {
                for (std::size_t i = 0; i < count; ++i) {
                    const double expected =
                        static_cast<double>(get_scalar(i));
                    const double actual =
                        static_cast<double>(get_simd(i));
                    if (!close_math_value(actual, expected, tolerance)) {
                        std::fprintf(
                            stderr,
                            "t2 mismatch kind=%s op=%zu count=%zu level=%s "
                            "i=%zu expected=%.17g actual=%.17g\n",
                            kind, op, count, level, i, expected, actual);
                        return false;
                    }
                }
                return true;
            };
            for (tensor_math_unary_op op : unary_ops) {
                std::vector<float> scalar32(count);
                std::vector<float> simd32(count);
                std::vector<double> scalar64(count);
                std::vector<double> simd64(count);
                set_simd_level("scalar");
                tensor_simd_math_unary_f32(in32.data(), scalar32.data(),
                                           count, static_cast<int>(op));
                tensor_simd_math_unary_f64(in64.data(), scalar64.data(),
                                           count, static_cast<int>(op));
                set_simd_level(level);
                tensor_simd_math_unary_f32(in32.data(), simd32.data(),
                                           count, static_cast<int>(op));
                tensor_simd_math_unary_f64(in64.data(), simd64.data(),
                                           count, static_cast<int>(op));
                const double tol = unary_tolerance(op, true);
                if (!compare([&](std::size_t i) { return scalar32[i]; },
                             [&](std::size_t i) { return simd32[i]; }, tol,
                             "unary32", static_cast<std::size_t>(op)) ||
                    !compare(
                        [&](std::size_t i) { return scalar64[i]; },
                        [&](std::size_t i) { return simd64[i]; },
                        unary_tolerance(op, false), "unary64",
                        static_cast<std::size_t>(op))) {
                    clear_simd_level();
                    return false;
                }
            }
            for (tensor_math_binary_op op : binary_ops) {
                std::vector<float> scalar32(count);
                std::vector<float> simd32(count);
                std::vector<double> scalar64(count);
                std::vector<double> simd64(count);
                set_simd_level("scalar");
                tensor_simd_math_binary_f32(
                    bin32.data(), other32.data(), scalar32.data(), count,
                    static_cast<int>(op));
                tensor_simd_math_binary_f64(
                    bin64.data(), other64.data(), scalar64.data(), count,
                    static_cast<int>(op));
                set_simd_level(level);
                tensor_simd_math_binary_f32(
                    bin32.data(), other32.data(), simd32.data(), count,
                    static_cast<int>(op));
                tensor_simd_math_binary_f64(
                    bin64.data(), other64.data(), simd64.data(), count,
                    static_cast<int>(op));
                if (!compare([&](std::size_t i) { return scalar32[i]; },
                             [&](std::size_t i) { return simd32[i]; }, 0.0,
                             "binary32", static_cast<std::size_t>(op)) ||
                    !compare(
                        [&](std::size_t i) { return scalar64[i]; },
                        [&](std::size_t i) { return simd64[i]; }, 0.0,
                        "binary64", static_cast<std::size_t>(op))) {
                    clear_simd_level();
                    return false;
                }
            }
        }

        /* Storage integration: contiguous f32/f64 use the SIMD wrapper;
         * non-contiguous views keep the scalar path with identical results. */
        tensor_error error;
        tensor_storage_ptr base =
            make_tensor(TENSOR_F64, {2, 3},
                        {0.5, 1.5, 2.5, 3.5, 4.5, 5.5});
        if (!base) {
            clear_simd_level();
            return false;
        }
        tensor_storage_ptr rounded;
        if (!tensor_math_unary(base, TENSOR_MATH_ROUND, &rounded, &error)) {
            clear_simd_level();
            return false;
        }
        const double expected_rounded[] = {1.0, 2.0, 3.0, 4.0, 5.0, 6.0};
        for (std::size_t i = 0; i < 6; ++i) {
            if (tensor_read_double(*rounded, i) != expected_rounded[i]) {
                clear_simd_level();
                return false;
            }
        }
        tensor_storage_ptr transposed = tensor_transpose_view(base, &error);
        if (!transposed) {
            clear_simd_level();
            return false;
        }
        tensor_storage_ptr floored;
        if (!tensor_math_unary(transposed, TENSOR_MATH_FLOOR, &floored,
                               &error)) {
            clear_simd_level();
            return false;
        }
        const double expected_floor[] = {0.0, 3.0, 1.0, 4.0, 2.0, 5.0};
        for (std::size_t i = 0; i < 6; ++i) {
            if (tensor_read_double(*floored, i) != expected_floor[i]) {
                clear_simd_level();
                return false;
            }
        }
        tensor_storage_ptr base32 =
            make_tensor(TENSOR_F32, {6},
                        {0.5, 1.5, 2.5, 3.5, 4.5, 5.5});
        tensor_storage_ptr other32 =
            make_tensor(TENSOR_F32, {6},
                        {1.0, 1.0, 1.0, 1.0, 1.0, 1.0});
        tensor_storage_ptr maximum32;
        if (!base32 || !other32 ||
            !tensor_math_binary(base32, other32, TENSOR_MATH_MAXIMUM,
                                &maximum32, &error) ||
            maximum32->dtype != TENSOR_F32) {
            clear_simd_level();
            return false;
        }
        const double expected_maximum[] = {1.0, 1.5, 2.5, 3.5, 4.5, 5.5};
        for (std::size_t i = 0; i < 6; ++i) {
            if (tensor_read_double(*maximum32, i) != expected_maximum[i]) {
                clear_simd_level();
                return false;
            }
        }
    }
    clear_simd_level();
    return true;
}

bool check_t1_kernels() {
    const std::size_t sizes[] = {0, 1, 3, 4, 7, 8, 9, 15, 16, 17, 31, 32,
                                 33};
    const double compare_left[] = {
        -2.5, -0.0, 0.0, 1.0, -1.0,
        std::numeric_limits<double>::infinity(),
        -std::numeric_limits<double>::infinity(),
        std::numeric_limits<double>::quiet_NaN(),
        0.5, -0.5, 3.0, 3.0000001, 1e30, -1e30,
        std::numeric_limits<double>::quiet_NaN(),
        -std::numeric_limits<double>::infinity(),
    };
    const double compare_right[] = {
        -2.5, 0.0, -0.0, 2.0, -1.0,
        std::numeric_limits<double>::infinity(),
        std::numeric_limits<double>::infinity(),
        1.0, -0.5, 0.5, 3.0, 3.0, 1e30, -1e30, 2.0,
        std::numeric_limits<double>::quiet_NaN(),
    };
    const double logical_left[] = {
        0.0, -0.0, 1.0, -2.5,
        std::numeric_limits<double>::quiet_NaN(),
        std::numeric_limits<double>::infinity(),
        -std::numeric_limits<double>::infinity(), 0.5,
        0.0, 0.0,
        std::numeric_limits<double>::quiet_NaN(),
        5.0, -5.0, 0.1, -0.1, 0.0,
    };
    const double logical_right[] = {
        0.0, 3.0, 0.0, -2.5, 0.0,
        std::numeric_limits<double>::quiet_NaN(),
        std::numeric_limits<double>::infinity(), 0.0,
        0.0, 1.0,
        std::numeric_limits<double>::quiet_NaN(),
        0.0, 2.0, 0.0, -0.1, 1.0,
    };
    const double fp_values[] = {
        0.0, -0.0, 1.0, -1.0,
        std::numeric_limits<double>::quiet_NaN(),
        std::numeric_limits<double>::infinity(),
        -std::numeric_limits<double>::infinity(), 1e-300, 1e-40,
        std::numeric_limits<double>::max(),
        std::numeric_limits<double>::denorm_min(), -std::numeric_limits<double>::denorm_min(),
        2.0, -2.0, 1e300, -1e300,
    };
    for (const char *level : {"scalar", "avx2"}) {
        for (std::size_t count : sizes) {
            std::vector<float> left32(count);
            std::vector<float> right32(count);
            std::vector<double> left64(count);
            std::vector<double> right64(count);
            std::vector<std::uint8_t> leftu8(count);
            std::vector<std::uint8_t> rightu8(count);
            for (std::size_t i = 0; i < count; ++i) {
                left32[i] = static_cast<float>(
                    compare_left[i % 16]);
                right32[i] = static_cast<float>(
                    compare_right[i % 16]);
                left64[i] = compare_left[i % 16];
                right64[i] = compare_right[i % 16];
                leftu8[i] = static_cast<std::uint8_t>(
                    (i % 5 == 0) ? 0 : ((i * 37 + 1) & 0xFF));
                rightu8[i] = static_cast<std::uint8_t>(
                    (i % 7 == 0) ? 0 : ((i * 53 + 3) & 0xFF));
            }
            auto compare_masks = [&](auto &&run, const char *kind,
                                     int op) {
                std::vector<unsigned char> reference(count, 0xAA);
                std::vector<unsigned char> actual(count, 0x55);
                set_simd_level("scalar");
                run(reference);
                set_simd_level(level);
                run(actual);
                if (actual != reference) {
                    std::fprintf(stderr,
                                 "t1 mismatch kind=%s op=%d count=%zu "
                                 "level=%s\n",
                                 kind, op, count, level);
                    return false;
                }
                return true;
            };
            for (int op = 0; op < 6; ++op) {
                if (!compare_masks(
                        [&](const std::vector<unsigned char> &out) {
                            tensor_simd_compare_f32(
                                left32.data(), right32.data(),
                                const_cast<unsigned char *>(out.data()),
                                count, op);
                        },
                        "compare32", op) ||
                    !compare_masks(
                        [&](const std::vector<unsigned char> &out) {
                            tensor_simd_compare_f64(
                                left64.data(), right64.data(),
                                const_cast<unsigned char *>(out.data()),
                                count, op);
                        },
                        "compare64", op)) {
                    clear_simd_level();
                    return false;
                }
            }
            for (int op = 0; op < 2; ++op) {
                std::vector<float> l32(count);
                std::vector<float> r32(count);
                std::vector<double> l64(count);
                std::vector<double> r64(count);
                for (std::size_t i = 0; i < count; ++i) {
                    l32[i] = static_cast<float>(logical_left[i % 16]);
                    r32[i] = static_cast<float>(logical_right[i % 16]);
                    l64[i] = logical_left[i % 16];
                    r64[i] = logical_right[i % 16];
                }
                if (!compare_masks(
                        [&](const std::vector<unsigned char> &out) {
                            tensor_simd_logical_binary_f32(
                                l32.data(), r32.data(),
                                const_cast<unsigned char *>(out.data()),
                                count, op);
                        },
                        "logical_f32", op) ||
                    !compare_masks(
                        [&](const std::vector<unsigned char> &out) {
                            tensor_simd_logical_binary_f64(
                                l64.data(), r64.data(),
                                const_cast<unsigned char *>(out.data()),
                                count, op);
                        },
                        "logical_f64", op) ||
                    !compare_masks(
                        [&](const std::vector<unsigned char> &out) {
                            tensor_simd_logical_binary_u8(
                                leftu8.data(), rightu8.data(),
                                const_cast<unsigned char *>(out.data()),
                                count, op);
                        },
                        "logical_u8", op)) {
                    clear_simd_level();
                    return false;
                }
            }
            std::vector<float> not32(count);
            std::vector<double> not64(count);
            for (std::size_t i = 0; i < count; ++i) {
                not32[i] = static_cast<float>(logical_left[i % 16]);
                not64[i] = logical_left[i % 16];
            }
            if (!compare_masks(
                    [&](const std::vector<unsigned char> &out) {
                        tensor_simd_logical_not_f32(
                            not32.data(),
                            const_cast<unsigned char *>(out.data()), count);
                    },
                    "not_f32", 0) ||
                !compare_masks(
                    [&](const std::vector<unsigned char> &out) {
                        tensor_simd_logical_not_f64(
                            not64.data(),
                            const_cast<unsigned char *>(out.data()), count);
                    },
                    "not_f64", 0) ||
                !compare_masks(
                    [&](const std::vector<unsigned char> &out) {
                        tensor_simd_logical_not_u8(
                            leftu8.data(),
                            const_cast<unsigned char *>(out.data()), count);
                    },
                    "not_u8", 0)) {
                clear_simd_level();
                return false;
            }
            std::vector<float> fp32(count);
            std::vector<double> fp64(count);
            for (std::size_t i = 0; i < count; ++i) {
                fp32[i] = static_cast<float>(fp_values[i % 16]);
                fp64[i] = fp_values[i % 16];
            }
            for (int op = 0; op < 3; ++op) {
                if (!compare_masks(
                        [&](const std::vector<unsigned char> &out) {
                            tensor_simd_fp_check_f32(
                                fp32.data(),
                                const_cast<unsigned char *>(out.data()),
                                count, op);
                        },
                        "fp_f32", op) ||
                    !compare_masks(
                        [&](const std::vector<unsigned char> &out) {
                            tensor_simd_fp_check_f64(
                                fp64.data(),
                                const_cast<unsigned char *>(out.data()),
                                count, op);
                        },
                        "fp_f64", op)) {
                    clear_simd_level();
                    return false;
                }
            }
        }
        set_simd_level(level);

        tensor_error error;
        tensor_storage_ptr left = make_tensor(
            TENSOR_F32, {2, 3}, {1.0, 2.0, 3.0, 4.0, 5.0, 6.0});
        tensor_storage_ptr right = make_tensor(
            TENSOR_F32, {2, 3}, {1.0, 4.0, 2.0, 4.0, 6.0, 5.0});
        if (!left || !right) {
            clear_simd_level();
            return false;
        }
        tensor_storage_ptr compared;
        if (!tensor_compare(left, right, TENSOR_CMP_GT, &compared, &error) ||
            compared->dtype != TENSOR_U8 ||
            compared->shape != std::vector<std::size_t>({2, 3})) {
            clear_simd_level();
            return false;
        }
        const unsigned char expected_cmp[] = {0, 0, 1, 0, 0, 1};
        for (std::size_t i = 0; i < 6; ++i) {
            if (compared->host_bytes()[i] != expected_cmp[i]) {
                clear_simd_level();
                return false;
            }
        }
        tensor_storage_ptr transposed = tensor_transpose_view(left, &error);
        tensor_storage_ptr transposed_cmp;
        if (!transposed ||
            !tensor_compare(transposed, transposed, TENSOR_CMP_EQ,
                            &transposed_cmp, &error) ||
            transposed_cmp->shape !=
                std::vector<std::size_t>({3, 2})) {
            clear_simd_level();
            return false;
        }
        for (std::size_t i = 0; i < 6; ++i) {
            if (transposed_cmp->host_bytes()[i] != 1) {
                clear_simd_level();
                return false;
            }
        }
        tensor_storage_ptr mask_a = make_tensor(
            TENSOR_U8, {6}, {0, 1, 2, 0, 255, 1});
        tensor_storage_ptr mask_b = make_tensor(
            TENSOR_U8, {6}, {0, 0, 1, 2, 255, 0});
        tensor_storage_ptr logical;
        if (!mask_a || !mask_b ||
            !tensor_logical_binary(mask_a, mask_b, TENSOR_LOGICAL_AND,
                                   &logical, &error) ||
            !tensor_logical_not(mask_a, &logical, &error)) {
            clear_simd_level();
            return false;
        }
        const unsigned char expected_not[] = {1, 0, 0, 1, 0, 0};
        for (std::size_t i = 0; i < 6; ++i) {
            if (logical->host_bytes()[i] != expected_not[i]) {
                clear_simd_level();
                return false;
            }
        }
        tensor_storage_ptr fp_source = make_tensor(
            TENSOR_F32, {6},
            {0.0, std::numeric_limits<double>::quiet_NaN(),
             std::numeric_limits<double>::infinity(),
             -std::numeric_limits<double>::infinity(), -0.0, 1.5});
        tensor_storage_ptr fp_mask;
        if (!fp_source ||
            !tensor_fp_check(fp_source, TENSOR_FP_ISFINITE, &fp_mask,
                             &error) ||
            !tensor_fp_check(fp_source, TENSOR_FP_ISNAN, &fp_mask,
                             &error) ||
            !tensor_fp_check(fp_source, TENSOR_FP_ISINF, &fp_mask,
                             &error)) {
            clear_simd_level();
            return false;
        }
        const unsigned char expected_finite[] = {1, 0, 0, 0, 1, 1};
        if (!tensor_fp_check(fp_source, TENSOR_FP_ISFINITE, &fp_mask,
                             &error)) {
            clear_simd_level();
            return false;
        }
        for (std::size_t i = 0; i < 6; ++i) {
            if (fp_mask->host_bytes()[i] != expected_finite[i]) {
                clear_simd_level();
                return false;
            }
        }
    }
    clear_simd_level();
    return true;
}

bool check_t3_nonzero_kernels() {
    const std::size_t sizes[] = {0, 1, 3, 4, 7, 8, 9, 15, 16, 17, 31, 32,
                                 33, 64};
    const double base_values[] = {
        0.0, -0.0, 1.0, -2.5,
        std::numeric_limits<double>::quiet_NaN(),
        std::numeric_limits<double>::infinity(),
        -std::numeric_limits<double>::infinity(), 0.5,
        0.0, 3.0, -1.0, 0.0, 7.0, -7.0, 0.25, 0.0,
    };
    for (const char *level : {"scalar", "avx2"}) {
        for (std::size_t count : sizes) {
            std::vector<float> f32(count);
            std::vector<double> f64(count);
            std::vector<std::uint8_t> u8(count);
            for (std::size_t i = 0; i < count; ++i) {
                f32[i] = static_cast<float>(base_values[i % 16]);
                f64[i] = base_values[i % 16];
                u8[i] = static_cast<std::uint8_t>(
                    (i % 3 == 0) ? 0 : ((i * 41 + 1) & 0xFF));
            }
            set_simd_level("scalar");
            const std::uint64_t ref32 =
                tensor_simd_count_nonzero_f32(f32.data(), count);
            const std::uint64_t ref64 =
                tensor_simd_count_nonzero_f64(f64.data(), count);
            const std::uint64_t refu8 =
                tensor_simd_count_nonzero_u8(u8.data(), count);
            set_simd_level(level);
            if (tensor_simd_count_nonzero_f32(f32.data(), count) != ref32 ||
                tensor_simd_count_nonzero_f64(f64.data(), count) != ref64 ||
                tensor_simd_count_nonzero_u8(u8.data(), count) != refu8) {
                std::fprintf(stderr,
                             "t3 full count mismatch count=%zu level=%s\n",
                             count, level);
                clear_simd_level();
                return false;
            }
        }
        const std::size_t layouts[][3] = {
            {1, 1, 1}, {2, 3, 1}, {2, 3, 2}, {2, 3, 3},
            {1, 4, 7}, {2, 5, 8}, {3, 2, 9}, {1, 0, 4},
            {2, 0, 5}, {2, 4, 0},
        };
        for (const auto &layout : layouts) {
            const std::size_t outer = layout[0];
            const std::size_t axis = layout[1];
            const std::size_t inner = layout[2];
            const std::size_t total = outer * axis * inner;
            const std::size_t lanes = outer * inner;
            std::vector<float> f32(total);
            std::vector<double> f64(total);
            for (std::size_t i = 0; i < total; ++i) {
                const double value =
                    base_values[(i * 3 + outer + inner) % 16];
                f32[i] = static_cast<float>(value);
                f64[i] = value;
            }
            std::vector<std::uint64_t> ref32(lanes, 0xAA);
            std::vector<std::uint64_t> ref64(lanes, 0xBB);
            std::vector<std::uint64_t> act32(lanes, 0xCC);
            std::vector<std::uint64_t> act64(lanes, 0xDD);
            set_simd_level("scalar");
            tensor_simd_count_nonzero_axis_f32(
                f32.data(), ref32.data(), outer, axis, inner);
            tensor_simd_count_nonzero_axis_f64(
                f64.data(), ref64.data(), outer, axis, inner);
            set_simd_level(level);
            tensor_simd_count_nonzero_axis_f32(
                f32.data(), act32.data(), outer, axis, inner);
            tensor_simd_count_nonzero_axis_f64(
                f64.data(), act64.data(), outer, axis, inner);
            if (act32 != ref32 || act64 != ref64) {
                std::fprintf(
                    stderr,
                    "t3 axis count mismatch outer=%zu axis=%zu inner=%zu "
                    "level=%s\n",
                    outer, axis, inner, level);
                clear_simd_level();
                return false;
            }
        }
        set_simd_level(level);

        tensor_error error;
        tensor_storage_ptr t64 = make_tensor(
            TENSOR_F64, {2, 3}, {0.0, 1.0, 0.0, 2.0, 0.0, -5.0});
        if (!t64) {
            clear_simd_level();
            return false;
        }
        tensor_number scalar;
        if (!tensor_reduce_extra(t64, TENSOR_EXTRA_COUNT_NONZERO, -1, false,
                                 &scalar, nullptr, &error) ||
            !scalar.is_int || scalar.integer != 3) {
            clear_simd_level();
            return false;
        }
        if (!tensor_reduce_extra(t64, TENSOR_EXTRA_ANY, -1, false, &scalar,
                                 nullptr, &error) ||
            !scalar.is_int || scalar.integer != 1) {
            clear_simd_level();
            return false;
        }
        if (!tensor_reduce_extra(t64, TENSOR_EXTRA_ALL, -1, false, &scalar,
                                 nullptr, &error) ||
            !scalar.is_int || scalar.integer != 0) {
            clear_simd_level();
            return false;
        }
        tensor_storage_ptr axis1;
        if (!tensor_reduce_extra(t64, TENSOR_EXTRA_COUNT_NONZERO, 1, false,
                                 nullptr, &axis1, &error) ||
            axis1->shape != std::vector<std::size_t>({2}) ||
            tensor_read_double(*axis1, 0) != 1.0 ||
            tensor_read_double(*axis1, 1) != 2.0) {
            clear_simd_level();
            return false;
        }
        tensor_storage_ptr axis0;
        if (!tensor_reduce_extra(t64, TENSOR_EXTRA_COUNT_NONZERO, 0, false,
                                 nullptr, &axis0, &error) ||
            axis0->shape != std::vector<std::size_t>({3}) ||
            tensor_read_double(*axis0, 0) != 1.0 ||
            tensor_read_double(*axis0, 1) != 1.0 ||
            tensor_read_double(*axis0, 2) != 1.0) {
            clear_simd_level();
            return false;
        }
        tensor_storage_ptr t32 = make_tensor(
            TENSOR_F32, {2, 3}, {0.0, 1.0, 0.0, 2.0, 0.0, 3.0});
        tensor_storage_ptr f32_axis0;
        if (!t32 ||
            !tensor_reduce_extra(t32, TENSOR_EXTRA_ANY, 0, false, nullptr,
                                 &f32_axis0, &error) ||
            f32_axis0->shape != std::vector<std::size_t>({3}) ||
            tensor_read_double(*f32_axis0, 0) != 1.0 ||
            tensor_read_double(*f32_axis0, 1) != 1.0 ||
            tensor_read_double(*f32_axis0, 2) != 1.0) {
            clear_simd_level();
            return false;
        }
        tensor_storage_ptr tu8 = make_tensor(
            TENSOR_U8, {2, 3}, {0.0, 1.0, 2.0, 0.0, 0.0, 0.0});
        tensor_storage_ptr u8_count;
        tensor_storage_ptr u8_all;
        if (!tu8 ||
            !tensor_reduce_extra(tu8, TENSOR_EXTRA_COUNT_NONZERO, 1, false,
                                 nullptr, &u8_count, &error) ||
            !tensor_reduce_extra(tu8, TENSOR_EXTRA_ALL, 1, false, nullptr,
                                 &u8_all, &error) ||
            tensor_read_double(*u8_count, 0) != 2.0 ||
            tensor_read_double(*u8_count, 1) != 0.0 ||
            tensor_read_double(*u8_all, 0) != 0.0 ||
            tensor_read_double(*u8_all, 1) != 0.0) {
            clear_simd_level();
            return false;
        }
        tensor_storage_ptr empty_axis = make_tensor(TENSOR_F64, {2, 0}, {});
        tensor_storage_ptr empty_count;
        tensor_storage_ptr empty_all;
        tensor_storage_ptr empty_any;
        if (!empty_axis ||
            !tensor_reduce_extra(empty_axis, TENSOR_EXTRA_COUNT_NONZERO, 1,
                                 false, nullptr, &empty_count, &error) ||
            !tensor_reduce_extra(empty_axis, TENSOR_EXTRA_ALL, 1, false,
                                 nullptr, &empty_all, &error) ||
            !tensor_reduce_extra(empty_axis, TENSOR_EXTRA_ANY, 1, false,
                                 nullptr, &empty_any, &error) ||
            tensor_read_double(*empty_count, 0) != 0.0 ||
            tensor_read_double(*empty_count, 1) != 0.0 ||
            tensor_read_double(*empty_all, 0) != 1.0 ||
            tensor_read_double(*empty_all, 1) != 1.0 ||
            tensor_read_double(*empty_any, 0) != 0.0 ||
            tensor_read_double(*empty_any, 1) != 0.0) {
            clear_simd_level();
            return false;
        }
    }
    clear_simd_level();
    return true;
}

bool check_signed_reductions() {
    const std::size_t sizes[] = {0, 1, 7, 8, 9, 15, 16, 17, 31, 32, 33, 64,
                                 101};
    for (const char *level : {"scalar", "avx2"}) {
        set_simd_level(level);
        for (std::size_t count : sizes) {
            std::vector<std::int8_t> i8(count);
            std::vector<std::int16_t> i16(count);
            std::vector<std::int32_t> i32(count);
            for (std::size_t i = 0; i < count; ++i) {
                i8[i] = (std::int8_t)((int)(i % 251) - 125);
                i16[i] = (std::int16_t)((int)(i * 37 % 65521) - 32760);
                i32[i] = (std::int32_t)(i * 2654435u) - 1000000000;
            }
            auto check_all = [&](const auto &values, auto sum_fn, auto min_fn,
                                 auto max_fn) {
                std::int64_t expected_sum = 0;
                for (auto value : values)
                    expected_sum += (std::int64_t)value;
                std::int64_t expected_min = 0;
                std::int64_t expected_max = 0;
                if (!values.empty()) {
                    expected_min = (std::int64_t)values[0];
                    expected_max = (std::int64_t)values[0];
                    for (auto value : values) {
                        expected_min = std::min(expected_min,
                                                (std::int64_t)value);
                        expected_max = std::max(expected_max,
                                                (std::int64_t)value);
                    }
                }
                if (sum_fn(values.data(), values.size()) != expected_sum)
                    return false;
                if (!values.empty() &&
                    (min_fn(values.data(), values.size()) != expected_min ||
                     max_fn(values.data(), values.size()) != expected_max))
                    return false;
                return true;
            };
            if (!check_all(i8, tensor_simd_sum_i8, tensor_simd_min_i8,
                           tensor_simd_max_i8) ||
                !check_all(i16, tensor_simd_sum_i16, tensor_simd_min_i16,
                           tensor_simd_max_i16) ||
                !check_all(i32, tensor_simd_sum_i32, tensor_simd_min_i32,
                           tensor_simd_max_i32)) {
                std::fprintf(stderr,
                             "signed reduction mismatch count=%zu level=%s\n",
                             count, level);
                clear_simd_level();
                return false;
            }
        }
    }
    clear_simd_level();
    return true;
}

bool check_cache_topology() {
    const ski::cpu::cache_topology topology =
        ski::cpu::detect_cache_topology();
    if (topology.line_size == 0 ||
        (topology.line_size & (topology.line_size - 1)) != 0)
        return false;
    if (topology.l1d < topology.line_size)
        return false;
    if (topology.l2 != 0 && topology.l2 < topology.l1d)
        return false;
    if (topology.l3 != 0 && topology.l2 != 0 && topology.l3 < topology.l2)
        return false;

#if defined(_WIN32)
    _putenv_s("SKI_CACHE_OVERRIDE", "l1=16384,l2=131072,l3=1048576,line=128");
#else
    setenv("SKI_CACHE_OVERRIDE", "l1=16384,l2=131072,l3=1048576,line=128", 1);
#endif
    const ski::cpu::cache_topology overridden =
        ski::cpu::detect_cache_topology();
#if defined(_WIN32)
    _putenv_s("SKI_CACHE_OVERRIDE", "");
#else
    unsetenv("SKI_CACHE_OVERRIDE");
#endif
    if (overridden.l1d != 16384 || overridden.l2 != 131072 ||
        overridden.l3 != 1048576 || overridden.line_size != 128) {
        std::fprintf(stderr,
                     "cache override not applied: l1=%zu l2=%zu l3=%zu "
                     "line=%zu\n",
                     overridden.l1d, overridden.l2, overridden.l3,
                     overridden.line_size);
        return false;
    }
    return true;
}

tensor_storage_ptr make_tensor(tensor_dtype dtype,
                               const std::vector<std::size_t> &shape,
                               const std::vector<double> &values) {
    tensor_error error;
    tensor_storage_ptr matrix = tensor_new_storage(dtype, shape, &error);
    if (!matrix) {
        std::fprintf(stderr, "cannot allocate test tensor: %s\n",
                     error.message.c_str());
        return nullptr;
    }
    for (std::size_t i = 0; i < values.size(); ++i) {
        if (!tensor_write_double(*matrix, i, values[i], &error)) {
            std::fprintf(stderr, "cannot write test tensor: %s\n",
                         error.message.c_str());
            return nullptr;
        }
    }
    return matrix;
}

tensor_storage_ptr make_matrix(tensor_dtype dtype, std::size_t n,
                               const std::vector<double> &values) {
    return make_tensor(dtype, {n, n}, values);
}

bool check_parallel_integer_matmul() {
    const std::size_t m = 37;
    const std::size_t k = 29;
    const std::size_t n = 31;
    const tensor_dtype dtypes[] = {TENSOR_I16, TENSOR_I32, TENSOR_I64,
                                   TENSOR_U16, TENSOR_U32};
    for (tensor_dtype dtype : dtypes) {
        const bool unsigned_dtype =
            dtype == TENSOR_U16 || dtype == TENSOR_U32;
        std::vector<double> left_values(m * k);
        std::vector<double> right_values(k * n);
        for (std::size_t i = 0; i < left_values.size(); ++i)
            left_values[i] = unsigned_dtype
                                 ? (double)(i % 17)
                                 : (double)((int)(i % 17) - 8);
        for (std::size_t i = 0; i < right_values.size(); ++i)
            right_values[i] = unsigned_dtype
                                  ? (double)(i % 13)
                                  : (double)((int)(i % 13) - 6);
        tensor_storage_ptr left = make_tensor(dtype, {m, k}, left_values);
        tensor_storage_ptr right = make_tensor(dtype, {k, n}, right_values);
        if (!left || !right)
            return false;
        tensor_error error;
        ski::tensor_parallel::set_threads(1);
        tensor_storage_ptr reference;
        if (!tensor_matmul(left, right, &reference, &error)) {
            std::fprintf(stderr, "integer matmul reference failed: %s\n",
                         error.message.c_str());
            ski::tensor_parallel::set_threads(0);
            return false;
        }
        for (int threads : {2, 4, 8}) {
            ski::tensor_parallel::set_threads(threads);
            tensor_storage_ptr actual;
            if (!tensor_matmul(left, right, &actual, &error)) {
                std::fprintf(stderr,
                             "integer matmul failed threads=%d: %s\n",
                             threads, error.message.c_str());
                ski::tensor_parallel::set_threads(0);
                return false;
            }
            if (actual->count() != reference->count()) {
                ski::tensor_parallel::set_threads(0);
                return false;
            }
            for (std::size_t i = 0; i < reference->count(); ++i) {
                if (tensor_read_double(*actual, i) !=
                    tensor_read_double(*reference, i)) {
                    std::fprintf(
                        stderr,
                        "integer matmul mismatch dtype=%d threads=%d i=%zu\n",
                        (int)dtype, threads, i);
                    ski::tensor_parallel::set_threads(0);
                    return false;
                }
            }
        }
    }

    /* i16 has a dedicated SIMD kernel: scalar and avx2 agree. */
    {
        const std::size_t size = 64;
        std::vector<double> left_values(size * size);
        std::vector<double> right_values(size * size);
        for (std::size_t i = 0; i < left_values.size(); ++i)
            left_values[i] = (double)((int)(i % 101) - 50);
        for (std::size_t i = 0; i < right_values.size(); ++i)
            right_values[i] = (double)((int)(i % 97) - 48);
        tensor_storage_ptr left =
            make_tensor(TENSOR_I16, {size, size}, left_values);
        tensor_storage_ptr right =
            make_tensor(TENSOR_I16, {size, size}, right_values);
        if (!left || !right)
            return false;
        tensor_error error;
        set_simd_level("scalar");
        tensor_storage_ptr reference;
        if (!tensor_matmul(left, right, &reference, &error)) {
            std::fprintf(stderr, "i16 scalar reference failed: %s\n",
                         error.message.c_str());
            clear_simd_level();
            return false;
        }
        set_simd_level("avx2");
        tensor_storage_ptr actual;
        const bool ok = tensor_matmul(left, right, &actual, &error);
        clear_simd_level();
        if (!ok || actual->count() != reference->count()) {
            std::fprintf(stderr, "i16 avx2 failed: ok=%d error=%s\n", (int)ok,
                         error.message.c_str());
            return false;
        }
        for (std::size_t i = 0; i < reference->count(); ++i) {
            if (tensor_read_double(*actual, i) !=
                tensor_read_double(*reference, i)) {
                std::fprintf(stderr, "i16 matmul mismatch i=%zu\n", i);
                return false;
            }
        }
    }

    /* i32 has a dedicated SIMD kernel as well: scalar and avx2 agree. */
    {
        const std::size_t size = 64;
        std::vector<double> left_values(size * size);
        std::vector<double> right_values(size * size);
        for (std::size_t i = 0; i < left_values.size(); ++i)
            left_values[i] = (double)((int)(i % 11) - 5);
        for (std::size_t i = 0; i < right_values.size(); ++i)
            right_values[i] = (double)((int)(i % 7) - 3);
        tensor_storage_ptr left =
            make_tensor(TENSOR_I32, {size, size}, left_values);
        tensor_storage_ptr right =
            make_tensor(TENSOR_I32, {size, size}, right_values);
        if (!left || !right)
            return false;
        tensor_error error;
        set_simd_level("scalar");
        tensor_storage_ptr reference;
        if (!tensor_matmul(left, right, &reference, &error)) {
            std::fprintf(stderr, "i32 scalar reference failed: %s\n",
                         error.message.c_str());
            clear_simd_level();
            return false;
        }
        set_simd_level("avx2");
        tensor_storage_ptr actual;
        const bool ok = tensor_matmul(left, right, &actual, &error);
        clear_simd_level();
        if (!ok) {
            std::fprintf(stderr, "i32 avx2 failed: %s\n",
                         error.message.c_str());
            return false;
        }
        for (std::size_t i = 0; i < reference->count(); ++i) {
            if (tensor_read_double(*actual, i) !=
                tensor_read_double(*reference, i)) {
                std::fprintf(stderr, "i32 matmul mismatch i=%zu\n", i);
                return false;
            }
        }
    }

    /* i32 output overflow is reported. */
    {
        std::vector<double> big_values(64 * 64, 100000.0);
        tensor_storage_ptr big =
            make_tensor(TENSOR_I32, {64, 64}, big_values);
        if (!big)
            return false;
        tensor_error error;
        tensor_storage_ptr overflowed;
        if (tensor_matmul(big, big, &overflowed, &error) ||
            error.kind != "tensor.overflow") {
            std::fprintf(stderr, "i32 matmul overflow not reported\n");
            return false;
        }
    }

    /* Integer overflow is still reported once, from the caller thread. */
    std::vector<double> big_values(128 * 128, 30000.0);
    tensor_storage_ptr big =
        make_tensor(TENSOR_I16, {128, 128}, big_values);
    if (!big)
        return false;
    ski::tensor_parallel::set_threads(4);
    tensor_error error;
    tensor_storage_ptr overflowed;
    if (tensor_matmul(big, big, &overflowed, &error) ||
        error.kind != "tensor.overflow") {
        std::fprintf(stderr, "integer matmul overflow not reported\n");
        ski::tensor_parallel::set_threads(0);
        return false;
    }
    ski::tensor_parallel::set_threads(0);
    return true;
}

bool check_lu_det() {
    tensor_error error;
    double determinant = 0.0;
    tensor_lu factor;

    tensor_storage_ptr matrix =
        make_matrix(TENSOR_F64, 2, {1.0, 2.0, 3.0, 4.0});
    if (!matrix || !tensor_lu_factor(matrix, &factor, &error) ||
        !tensor_lu_det(factor, &determinant, &error) ||
        !close_enough(determinant, -2.0, 1e-12)) {
        std::fprintf(stderr, "LU determinant 2x2 failed\n");
        return false;
    }

    matrix = make_matrix(TENSOR_F64, 2, {0.0, 1.0, 1.0, 0.0});
    if (!matrix || !tensor_lu_factor(matrix, &factor, &error) ||
        !tensor_lu_det(factor, &determinant, &error) ||
        !close_enough(determinant, -1.0, 1e-12)) {
        std::fprintf(stderr, "LU permutation determinant failed\n");
        return false;
    }

    matrix = make_matrix(TENSOR_F64, 3,
                         {1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0, 9.0});
    if (!matrix || !tensor_lu_factor(matrix, &factor, &error) ||
        !factor.singular || !tensor_lu_det(factor, &determinant, &error) ||
        !close_enough(determinant, 0.0, 1e-12)) {
        std::fprintf(stderr, "LU singular determinant failed\n");
        return false;
    }

    matrix = make_matrix(TENSOR_F64, 0, {});
    if (!matrix || !tensor_lu_factor(matrix, &factor, &error) ||
        !tensor_lu_det(factor, &determinant, &error) ||
        !close_enough(determinant, 1.0, 1e-12)) {
        std::fprintf(stderr, "LU empty determinant failed\n");
        return false;
    }
    return true;
}

bool check_lu_solve() {
    tensor_error error;
    tensor_lu factor;
    tensor_storage_ptr matrix =
        make_matrix(TENSOR_F64, 2, {4.0, 3.0, 6.0, 3.0});
    if (!matrix || !tensor_lu_factor(matrix, &factor, &error))
        return false;

    tensor_storage_ptr rhs =
        make_tensor(TENSOR_F64, {2}, {10.0, 12.0});
    tensor_storage_ptr result;
    if (!rhs || !tensor_lu_solve(factor, rhs, &result, &error) ||
        !close_enough(tensor_read_double(*result, 0), 1.0, 1e-12) ||
        !close_enough(tensor_read_double(*result, 1), 2.0, 1e-12)) {
        std::fprintf(stderr, "LU vector solve failed\n");
        return false;
    }

    rhs = make_tensor(TENSOR_F64, {2, 2}, {10.0, 1.0, 12.0, 0.0});
    if (!rhs || !tensor_lu_solve(factor, rhs, &result, &error) ||
        !close_enough(tensor_read_double(*result, 0), 1.0, 1e-12) ||
        !close_enough(tensor_read_double(*result, 1), -0.5, 1e-12) ||
        !close_enough(tensor_read_double(*result, 2), 2.0, 1e-12) ||
        !close_enough(tensor_read_double(*result, 3), 1.0, 1e-12)) {
        std::fprintf(stderr, "LU matrix solve failed\n");
        return false;
    }

    matrix = make_matrix(TENSOR_F64, 2, {1.0, 2.0, 2.0, 4.0});
    if (!matrix || !tensor_lu_factor(matrix, &factor, &error) ||
        !factor.singular) {
        std::fprintf(stderr, "LU singular factor failed\n");
        return false;
    }
    rhs = make_tensor(TENSOR_F64, {2}, {1.0, 1.0});
    if (!rhs || tensor_lu_solve(factor, rhs, &result, &error)) {
        std::fprintf(stderr, "LU singular solve should fail\n");
        return false;
    }
    return true;
}

bool check_lu_inverse() {
    tensor_error error;
    tensor_lu factor;
    tensor_storage_ptr matrix =
        make_matrix(TENSOR_F64, 2, {4.0, 3.0, 6.0, 3.0});
    tensor_storage_ptr inverse;
    if (!matrix || !tensor_lu_factor(matrix, &factor, &error) ||
        !tensor_lu_inverse(factor, &inverse, &error)) {
        std::fprintf(stderr, "LU inverse failed\n");
        return false;
    }
    const double expected[] = {-0.5, 0.5, 1.0, -2.0 / 3.0};
    for (std::size_t i = 0; i < 4; ++i) {
        if (!close_enough(tensor_read_double(*inverse, i), expected[i],
                          1e-12)) {
            std::fprintf(stderr, "LU inverse value mismatch\n");
            return false;
        }
    }

    matrix = make_matrix(TENSOR_F64, 2, {1.0, 2.0, 2.0, 4.0});
    if (!matrix || !tensor_lu_factor(matrix, &factor, &error) ||
        !factor.singular || tensor_lu_inverse(factor, &inverse, &error)) {
        std::fprintf(stderr, "LU singular inverse should fail\n");
        return false;
    }
    return true;
}

bool check_lu_invalid() {
    tensor_error error;
    tensor_lu factor;
    tensor_storage_ptr matrix =
        make_matrix(TENSOR_F64, 2, {1.0, 0.0, 0.0,
                                    std::numeric_limits<double>::infinity()});
    if (!matrix || tensor_lu_factor(matrix, &factor, &error) ||
        error.kind != "linalg.invalid_value") {
        std::fprintf(stderr, "LU non-finite factor validation failed\n");
        return false;
    }

    matrix = make_matrix(TENSOR_F64, 2, {4.0, 3.0, 6.0, 3.0});
    tensor_storage_ptr rhs = make_tensor(
        TENSOR_F64, {2}, {1.0, std::numeric_limits<double>::quiet_NaN()});
    tensor_storage_ptr result;
    if (!matrix || !tensor_lu_factor(matrix, &factor, &error) || !rhs ||
        tensor_lu_solve(factor, rhs, &result, &error) ||
        error.kind != "linalg.invalid_value") {
        std::fprintf(stderr, "LU non-finite RHS validation failed\n");
        return false;
    }
    return true;
}

bool check_identity_diag() {
    tensor_error error;
    tensor_storage_ptr identity;
    if (!tensor_identity(TENSOR_F64, 3, &identity, &error)) {
        std::fprintf(stderr, "identity allocation failed\n");
        return false;
    }
    for (std::size_t i = 0; i < 3; ++i) {
        for (std::size_t j = 0; j < 3; ++j) {
            const double expected = i == j ? 1.0 : 0.0;
            if (!close_enough(tensor_read_double(*identity, i * 3 + j),
                              expected, 1e-12)) {
                std::fprintf(stderr, "identity value mismatch\n");
                return false;
            }
        }
    }

    tensor_storage_ptr vector =
        make_tensor(TENSOR_F64, {3}, {2.0, 3.0, 4.0});
    tensor_storage_ptr diagonal;
    if (!vector || !tensor_diag(vector, &diagonal, &error)) {
        std::fprintf(stderr, "diag allocation failed\n");
        return false;
    }
    const double expected[] = {2.0, 0.0, 0.0, 0.0, 3.0, 0.0,
                               0.0, 0.0, 4.0};
    for (std::size_t i = 0; i < 9; ++i) {
        if (!close_enough(tensor_read_double(*diagonal, i), expected[i],
                          1e-12)) {
            std::fprintf(stderr, "diag value mismatch\n");
            return false;
        }
    }
    return true;
}

bool scale2_op(const std::vector<tensor_storage_ptr> &inputs,
               const tensor_op_options &options,
               std::vector<tensor_storage_ptr> *outputs, void *user_data,
               tensor_error *error) {
    (void)options;
    (void)user_data;
    tensor_storage_ptr result;
    if (!tensor_scale(inputs[0], 2.0, false, 0, &result, error))
        return false;
    outputs->push_back(result);
    return true;
}

struct test_op_owner : tensor_op_owner {
    int binds = 0;
    int unbinds = 0;

    void bind() override { ++binds; }
    void unbind() override { ++unbinds; }
};

bool check_tensor_op_registry() {
    tensor_error error;

    if (tensor_op_bind("test.missing", &error) ||
        error.kind != "tensor.op_unknown") {
        std::fprintf(stderr, "missing tensor op did not report unknown\n");
        return false;
    }

    tensor_op_desc op;
    op.name = "test.scale2";
    op.version = 1;
    op.flags = TENSOR_OP_FLAG_DETERMINISTIC;
    op.input_count = 1;
    op.output_count = 1;
    op.call = scale2_op;

    if (!tensor_op_register(op, &error)) {
        std::fprintf(stderr, "tensor op registration failed: %s\n",
                     error.message.c_str());
        return false;
    }
    if (tensor_op_register(op, &error) || error.kind != "tensor.op_exists") {
        std::fprintf(stderr, "duplicate tensor op was not rejected\n");
        return false;
    }

    tensor_bound_op_ptr bound = tensor_op_bind(op.name, &error);
    if (!bound || bound->desc.name != op.name) {
        std::fprintf(stderr, "tensor op bind failed\n");
        return false;
    }

    tensor_storage_ptr input = make_tensor(TENSOR_F64, {3}, {1.0, 2.0, 3.0});
    std::vector<tensor_storage_ptr> inputs{input};
    std::vector<tensor_storage_ptr> outputs;
    tensor_op_options options;
    if (!input ||
        !tensor_op_call_bound(bound, inputs, options, &outputs, &error) ||
        outputs.size() != 1 ||
        !close_enough(tensor_read_double(*outputs[0], 0), 2.0, 1e-12) ||
        !close_enough(tensor_read_double(*outputs[0], 2), 6.0, 1e-12)) {
        std::fprintf(stderr, "bound tensor op call failed\n");
        return false;
    }

    outputs.clear();
    if (tensor_op_call_bound(bound, {}, options, &outputs, &error) ||
        error.kind != "tensor.op_arity") {
        std::fprintf(stderr, "tensor op arity was not validated\n");
        return false;
    }

    outputs.clear();
    if (!tensor_op_call(op.name, inputs, options, &outputs, &error) ||
        outputs.size() != 1) {
        std::fprintf(stderr, "named tensor op call failed\n");
        return false;
    }

    auto owner = std::make_shared<test_op_owner>();
    tensor_op_desc owned = op;
    owned.name = "test.owned";
    owned.owner = owner;
    if (!tensor_op_register(owned, &error)) {
        std::fprintf(stderr, "owned tensor op registration failed\n");
        return false;
    }
    {
        tensor_bound_op_ptr owned_bound = tensor_op_bind(owned.name, &error);
        if (!owned_bound || owner->binds != 1) {
            std::fprintf(stderr, "owned tensor op bind count mismatch\n");
            return false;
        }
    }
    if (owner->unbinds != 1) {
        std::fprintf(stderr, "owned tensor op unbind count mismatch\n");
        return false;
    }
    if (!tensor_op_unregister(owned.name, &error)) {
        std::fprintf(stderr, "owned tensor op unregister failed\n");
        return false;
    }

    if (!tensor_op_unregister(op.name, &error)) {
        std::fprintf(stderr, "tensor op unregister failed\n");
        return false;
    }
    if (tensor_op_bind(op.name, &error) ||
        error.kind != "tensor.op_unknown") {
        std::fprintf(stderr, "unregistered tensor op still resolves\n");
        return false;
    }

    outputs.clear();
    if (!tensor_op_call_bound(bound, inputs, options, &outputs, &error) ||
        outputs.size() != 1) {
        std::fprintf(stderr, "bound tensor op did not survive unregister\n");
        return false;
    }

    if (tensor_op_unregister(op.name, &error) ||
        error.kind != "tensor.op_unknown") {
        std::fprintf(stderr, "missing tensor op unregister was not rejected\n");
        return false;
    }
    return true;
}

bool check_eigh_core(tensor_dtype dtype, double epsilon) {
    tensor_error error;
    const std::vector<double> input{2.0, 1.0, 1.0, 2.0};
    tensor_storage_ptr matrix = make_matrix(dtype, 2, input);
    tensor_storage_ptr values;
    tensor_storage_ptr vectors;
    if (!matrix || !tensor_eigh(matrix, &values, &vectors, &error) ||
        !values || !vectors || values->shape != std::vector<std::size_t>{2} ||
        vectors->shape != std::vector<std::size_t>{2, 2}) {
        std::fprintf(stderr, "eigh failed: %s\n", error.message.c_str());
        return false;
    }
    if (!close_enough(tensor_read_double(*values, 0), 1.0, epsilon) ||
        !close_enough(tensor_read_double(*values, 1), 3.0, epsilon)) {
        std::fprintf(stderr, "eigh eigenvalues mismatch\n");
        return false;
    }
    const double a00 = tensor_read_double(*matrix, 0);
    const double a01 = tensor_read_double(*matrix, 1);
    const double a10 = tensor_read_double(*matrix, 2);
    const double a11 = tensor_read_double(*matrix, 3);
    for (std::size_t col = 0; col < 2; ++col) {
        const double lambda = tensor_read_double(*values, col);
        const double v0 = tensor_read_double(*vectors, col);
        const double v1 = tensor_read_double(*vectors, 2 + col);
        if (!close_enough(a00 * v0 + a01 * v1, lambda * v0, epsilon) ||
            !close_enough(a10 * v0 + a11 * v1, lambda * v1, epsilon) ||
            !close_enough(v0 * v0 + v1 * v1, 1.0, epsilon)) {
            std::fprintf(stderr, "eigh eigenvector mismatch\n");
            return false;
        }
    }
    return true;
}

bool check_2x2_eigen_precision() {
    for (tensor_dtype dtype : {TENSOR_F64, TENSOR_F32}) {
        tensor_error error;
        const std::vector<double> input{2.0, 1.0, 1.0, 2.0};
        tensor_storage_ptr matrix = make_matrix(dtype, 2, input);
        tensor_storage_ptr values;
        tensor_storage_ptr vectors;
        if (!matrix ||
            !tensor_eigh(matrix, &values, &vectors, &error) || !values ||
            tensor_read_double(*values, 0) != 1.0 ||
            tensor_read_double(*values, 1) != 3.0) {
            std::fprintf(stderr, "2x2 eigh precision mismatch\n");
            return false;
        }
        tensor_storage_ptr real_values;
        tensor_storage_ptr imag_values;
        if (!tensor_eigvals(matrix, &real_values, &imag_values, &error) ||
            !real_values || !imag_values ||
            tensor_read_double(*real_values, 0) != 1.0 ||
            tensor_read_double(*real_values, 1) != 3.0 ||
            tensor_read_double(*imag_values, 0) != 0.0 ||
            tensor_read_double(*imag_values, 1) != 0.0) {
            std::fprintf(stderr, "2x2 eigvals precision mismatch\n");
            return false;
        }
    }
    return true;
}

bool check_eigh() {
    if (!check_2x2_eigen_precision() ||
        !check_eigh_core(TENSOR_F64, 1e-12) ||
        !check_eigh_core(TENSOR_F32, 1e-5))
        return false;

    tensor_error error;
    const std::vector<double> input{4.0, 1.0, 0.0, 1.0, 3.0, 1.0,
                                    0.0, 1.0, 2.0};
    tensor_storage_ptr matrix = make_matrix(TENSOR_F64, 3, input);
    tensor_storage_ptr values;
    tensor_storage_ptr vectors;
    if (!matrix || !tensor_eigh(matrix, &values, &vectors, &error) ||
        !values || !vectors) {
        std::fprintf(stderr, "eigh 3x3 failed: %s\n", error.message.c_str());
        return false;
    }
    std::vector<double> v(9, 0.0);
    for (std::size_t i = 0; i < 9; ++i)
        v[i] = tensor_read_double(*vectors, i);
    for (std::size_t col = 0; col < 3; ++col) {
        const double lambda = tensor_read_double(*values, col);
        for (std::size_t row = 0; row < 3; ++row) {
            double sum = 0.0;
            for (std::size_t k = 0; k < 3; ++k)
                sum += input[row * 3 + k] * v[k * 3 + col];
            if (!close_enough(sum, lambda * v[row * 3 + col], 1e-10))
                return false;
        }
    }
    for (std::size_t c1 = 0; c1 < 3; ++c1) {
        for (std::size_t c2 = 0; c2 < 3; ++c2) {
            double dot = 0.0;
            for (std::size_t row = 0; row < 3; ++row)
                dot += v[row * 3 + c1] * v[row * 3 + c2];
            if (!close_enough(dot, c1 == c2 ? 1.0 : 0.0, 1e-10))
                return false;
        }
    }

    tensor_storage_ptr empty = make_tensor(TENSOR_F64, {0, 0}, {});
    tensor_storage_ptr empty_values;
    tensor_storage_ptr empty_vectors;
    if (!empty || !tensor_eigh(empty, &empty_values, &empty_vectors, &error) ||
        empty_values->shape != std::vector<std::size_t>{0} ||
        empty_vectors->shape != std::vector<std::size_t>{0, 0}) {
        std::fprintf(stderr, "eigh empty shape failed\n");
        return false;
    }
    tensor_storage_ptr non_square =
        make_tensor(TENSOR_F64, {2, 3}, {1, 2, 3, 4, 5, 6});
    if (!non_square ||
        tensor_eigh(non_square, &empty_values, &empty_vectors, &error) ||
        error.kind != "linalg.not_square") {
        std::fprintf(stderr, "eigh non-square error mismatch\n");
        return false;
    }
    return true;
}

bool check_eig_reconstruction(const std::vector<double> &matrix,
                              const tensor_storage_ptr &values_real,
                              const tensor_storage_ptr &values_imag,
                              const tensor_storage_ptr &vectors_real,
                              const tensor_storage_ptr &vectors_imag,
                              std::size_t n, double epsilon) {
    using complex = std::complex<double>;
    for (std::size_t col = 0; col < n; ++col) {
        const complex lambda(tensor_read_double(*values_real, col),
                             tensor_read_double(*values_imag, col));
        for (std::size_t row = 0; row < n; ++row) {
            complex sum(0.0, 0.0);
            for (std::size_t k = 0; k < n; ++k) {
                const complex vector_entry(
                    tensor_read_double(*vectors_real, k * n + col),
                    tensor_read_double(*vectors_imag, k * n + col));
                sum += matrix[row * n + k] * vector_entry;
            }
            const complex lhs_entry(
                tensor_read_double(*vectors_real, row * n + col),
                tensor_read_double(*vectors_imag, row * n + col));
            const complex rhs = lambda * lhs_entry;
            if (!close_enough(sum.real(), rhs.real(), epsilon) ||
                !close_enough(sum.imag(), rhs.imag(), epsilon))
                return false;
        }
    }
    return true;
}

bool check_eig_general_one(tensor_dtype dtype, double epsilon) {
    tensor_error error;
    const std::vector<double> rotation{0.0, -1.0, 1.0, 0.0};
    tensor_storage_ptr rot = make_matrix(dtype, 2, rotation);
    tensor_storage_ptr vr;
    tensor_storage_ptr vi;
    if (!rot || !tensor_eigvals(rot, &vr, &vi, &error) || !vr || !vi) {
        std::fprintf(stderr, "eigvals rotation failed: %s\n",
                     error.message.c_str());
        return false;
    }
    const double imag0 = tensor_read_double(*vi, 0);
    const double imag1 = tensor_read_double(*vi, 1);
    if (!close_enough(tensor_read_double(*vr, 0), 0.0, epsilon) ||
        !close_enough(tensor_read_double(*vr, 1), 0.0, epsilon) ||
        !close_enough(std::fabs(imag0), 1.0, epsilon) ||
        !close_enough(std::fabs(imag1), 1.0, epsilon)) {
        std::fprintf(stderr, "eigvals rotation values mismatch\n");
        return false;
    }
    tensor_storage_ptr er;
    tensor_storage_ptr ei;
    tensor_storage_ptr v_real;
    tensor_storage_ptr v_imag;
    if (!tensor_eig(rot, &er, &ei, &v_real, &v_imag, &error) ||
        !er || !ei || !v_real || !v_imag ||
        !check_eig_reconstruction(rotation, er, ei, v_real, v_imag, 2,
                                  epsilon)) {
        std::fprintf(stderr, "eig rotation reconstruction failed\n");
        return false;
    }

    const std::vector<double> dense{1.0, 2.0, 3.0, 4.0, 5.0, 6.0,
                                    7.0, 8.0, 10.0};
    tensor_storage_ptr matrix = make_matrix(dtype, 3, dense);
    if (!matrix || !tensor_eig(matrix, &er, &ei, &v_real, &v_imag, &error) ||
        !check_eig_reconstruction(dense, er, ei, v_real, v_imag, 3, epsilon)) {
        std::fprintf(stderr, "eig dense reconstruction failed\n");
        return false;
    }
    std::complex<double> trace(0.0, 0.0);
    std::complex<double> product(1.0, 0.0);
    for (std::size_t i = 0; i < 3; ++i) {
        const std::complex<double> value(tensor_read_double(*er, i),
                                          tensor_read_double(*ei, i));
        trace += value;
        product *= value;
    }
    if (!close_enough(trace.real(), 16.0, epsilon * 100.0) ||
        !close_enough(trace.imag(), 0.0, epsilon * 100.0) ||
        !close_enough(product.real(), -3.0, epsilon * 100.0) ||
        !close_enough(product.imag(), 0.0, epsilon * 100.0)) {
        std::fprintf(stderr, "eig dense trace/det mismatch\n");
        return false;
    }

    const std::vector<double> identity{1.0, 0.0, 0.0, 1.0};
    tensor_storage_ptr repeated = make_matrix(dtype, 2, identity);
    if (!repeated ||
        !tensor_eig(repeated, &er, &ei, &v_real, &v_imag, &error) ||
        !check_eig_reconstruction(identity, er, ei, v_real, v_imag, 2,
                                  epsilon)) {
        std::fprintf(stderr, "eig repeated reconstruction failed\n");
        return false;
    }
    for (std::size_t c1 = 0; c1 < 2; ++c1) {
        for (std::size_t c2 = 0; c2 < 2; ++c2) {
            std::complex<double> dot(0.0, 0.0);
            for (std::size_t row = 0; row < 2; ++row) {
                const std::complex<double> left(
                    tensor_read_double(*v_real, row * 2 + c1),
                    tensor_read_double(*v_imag, row * 2 + c1));
                const std::complex<double> right(
                    tensor_read_double(*v_real, row * 2 + c2),
                    tensor_read_double(*v_imag, row * 2 + c2));
                dot += std::conj(left) * right;
            }
            if (!close_enough(dot.real(), c1 == c2 ? 1.0 : 0.0, 1e-8) ||
                !close_enough(dot.imag(), 0.0, 1e-8)) {
                std::fprintf(stderr, "eig repeated eigenvectors not orthonormal\n");
                return false;
            }
        }
    }
    return true;
}

bool check_eig() {
    if (!check_eig_general_one(TENSOR_F64, 1e-9) ||
        !check_eig_general_one(TENSOR_F32, 1e-3))
        return false;
    tensor_error error;
    tensor_storage_ptr empty = make_tensor(TENSOR_F64, {0, 0}, {});
    tensor_storage_ptr vr;
    tensor_storage_ptr vi;
    tensor_storage_ptr mvr;
    tensor_storage_ptr mvi;
    if (!empty ||
        !tensor_eig(empty, &vr, &vi, &mvr, &mvi, &error) ||
        vr->shape != std::vector<std::size_t>{0} ||
        vi->shape != std::vector<std::size_t>{0} ||
        mvr->shape != std::vector<std::size_t>{0, 0} ||
        mvi->shape != std::vector<std::size_t>{0, 0}) {
        std::fprintf(stderr, "eig empty shape failed\n");
        return false;
    }
    tensor_storage_ptr non_square =
        make_tensor(TENSOR_F64, {2, 3}, {1, 2, 3, 4, 5, 6});
    if (!non_square ||
        tensor_eigvals(non_square, &vr, &vi, &error) ||
        error.kind != "linalg.not_square") {
        std::fprintf(stderr, "eigvals non-square error mismatch\n");
        return false;
    }
    return true;
}

bool make_complex_tensors(tensor_dtype dtype, std::size_t rows,
                          std::size_t cols,
                          const std::vector<std::complex<double>> &values,
                          tensor_storage_ptr *real_out,
                          tensor_storage_ptr *imag_out) {
    std::vector<double> real(values.size(), 0.0);
    std::vector<double> imag(values.size(), 0.0);
    for (std::size_t i = 0; i < values.size(); ++i) {
        real[i] = values[i].real();
        imag[i] = values[i].imag();
    }
    *real_out = make_tensor(dtype, {rows, cols}, real);
    *imag_out = make_tensor(dtype, {rows, cols}, imag);
    return *real_out && *imag_out;
}

bool complex_tensor_close(const tensor_storage &real,
                          const tensor_storage &imag, std::size_t count,
                          const std::vector<std::complex<double>> &expected,
                          double epsilon) {
    for (std::size_t i = 0; i < count; ++i) {
        if (!close_enough(tensor_read_double(real, i), expected[i].real(),
                          epsilon) ||
            !close_enough(tensor_read_double(imag, i), expected[i].imag(),
                          epsilon))
            return false;
    }
    return true;
}

bool check_complex_linalg_one(tensor_dtype dtype, double epsilon) {
    using complex = std::complex<double>;
    tensor_error error;
    const std::size_t n = 2;
    const std::vector<complex> a{complex(2.0, 1.0), complex(1.0, 0.0),
                                 complex(0.0, 0.0), complex(1.0, -1.0)};
    const std::vector<complex> known{
        complex(1.0, 0.5), complex(2.0, -1.0),
        complex(3.0, 2.0), complex(4.0, 1.5)};
    std::vector<complex> b(n * n, complex(0.0, 0.0));
    for (std::size_t i = 0; i < n; ++i)
        for (std::size_t j = 0; j < n; ++j)
            for (std::size_t k = 0; k < n; ++k)
                b[i * n + j] += a[i * n + k] * known[k * n + j];
    tensor_storage_ptr ar;
    tensor_storage_ptr ai;
    tensor_storage_ptr br;
    tensor_storage_ptr bi;
    if (!make_complex_tensors(dtype, n, n, a, &ar, &ai) ||
        !make_complex_tensors(dtype, n, n, b, &br, &bi))
        return false;

    tensor_storage_ptr solved_real;
    tensor_storage_ptr solved_imag;
    if (!tensor_complex_solve(ar, ai, br, bi, &solved_real, &solved_imag,
                              &error) ||
        !complex_tensor_close(*solved_real, *solved_imag, n * n, known,
                              epsilon)) {
        std::fprintf(stderr, "complex_solve fallback mismatch: %s\n",
                     error.message.c_str());
        return false;
    }

    tensor_storage_ptr inverse_real;
    tensor_storage_ptr inverse_imag;
    if (!tensor_complex_inverse(ar, ai, &inverse_real, &inverse_imag,
                                &error)) {
        std::fprintf(stderr, "complex_inverse fallback failed: %s\n",
                     error.message.c_str());
        return false;
    }
    const std::vector<complex> identity{complex(1.0, 0.0),
                                        complex(0.0, 0.0),
                                        complex(0.0, 0.0),
                                        complex(1.0, 0.0)};
    for (std::size_t row = 0; row < n; ++row) {
        for (std::size_t col = 0; col < n; ++col) {
            complex sum(0.0, 0.0);
            for (std::size_t k = 0; k < n; ++k) {
                const complex right(
                    tensor_read_double(*inverse_real, k * n + col),
                    tensor_read_double(*inverse_imag, k * n + col));
                sum += a[row * n + k] * right;
            }
            if (!close_enough(sum.real(), identity[row * n + col].real(),
                              epsilon * 10.0) ||
                !close_enough(sum.imag(), identity[row * n + col].imag(),
                              epsilon * 10.0)) {
                std::fprintf(stderr, "complex_inverse product mismatch\n");
                return false;
            }
        }
    }

    const std::vector<complex> diagonal{
        complex(1.0, 2.0), complex(0.0, 0.0),
        complex(0.0, 0.0), complex(3.0, -1.0)};
    tensor_storage_ptr dr;
    tensor_storage_ptr di;
    if (!make_complex_tensors(dtype, n, n, diagonal, &dr, &di))
        return false;
    tensor_storage_ptr det_real;
    tensor_storage_ptr det_imag;
    if (!tensor_complex_det(dr, di, &det_real, &det_imag, &error) ||
        !close_enough(tensor_read_double(*det_real, 0), 5.0, epsilon) ||
        !close_enough(tensor_read_double(*det_imag, 0), 5.0, epsilon)) {
        std::fprintf(stderr, "complex_det fallback mismatch\n");
        return false;
    }
    tensor_storage_ptr values_real;
    tensor_storage_ptr values_imag;
    if (!tensor_complex_eigvals(dr, di, &values_real, &values_imag,
                                &error)) {
        std::fprintf(stderr, "complex_eigvals fallback failed: %s\n",
                     error.message.c_str());
        return false;
    }
    for (std::size_t i = 0; i < n; ++i) {
        const complex value(tensor_read_double(*values_real, i),
                            tensor_read_double(*values_imag, i));
        const bool matches_first =
            close_enough(value.real(), 1.0, epsilon) &&
            close_enough(value.imag(), 2.0, epsilon);
        const bool matches_second =
            close_enough(value.real(), 3.0, epsilon) &&
            close_enough(value.imag(), -1.0, epsilon);
        if (!matches_first && !matches_second) {
            std::fprintf(stderr, "complex_eigvals values mismatch\n");
            return false;
        }
    }
    tensor_storage_ptr vectors_real;
    tensor_storage_ptr vectors_imag;
    if (!tensor_complex_eig(dr, di, &values_real, &values_imag,
                            &vectors_real, &vectors_imag, &error)) {
        std::fprintf(stderr, "complex_eig fallback failed: %s\n",
                     error.message.c_str());
        return false;
    }
    for (std::size_t col = 0; col < n; ++col) {
        const complex lambda(tensor_read_double(*values_real, col),
                             tensor_read_double(*values_imag, col));
        for (std::size_t row = 0; row < n; ++row) {
            complex sum(0.0, 0.0);
            for (std::size_t k = 0; k < n; ++k) {
                const complex entry(
                    tensor_read_double(*vectors_real, k * n + col),
                    tensor_read_double(*vectors_imag, k * n + col));
                sum += diagonal[row * n + k] * entry;
            }
            const complex entry(
                tensor_read_double(*vectors_real, row * n + col),
                tensor_read_double(*vectors_imag, row * n + col));
            const complex rhs = lambda * entry;
            if (!close_enough(sum.real(), rhs.real(), epsilon * 10.0) ||
                !close_enough(sum.imag(), rhs.imag(), epsilon * 10.0)) {
                std::fprintf(stderr, "complex_eig reconstruction mismatch\n");
                return false;
            }
        }
    }

    const std::vector<complex> dense{
        complex(1.0, 2.0), complex(3.0, -1.0), complex(0.0, 0.0),
        complex(0.5, -2.0), complex(-1.0, 4.0), complex(2.0, 1.0),
        complex(1.0, 1.0), complex(0.0, -1.0), complex(2.0, -3.0)};
    tensor_storage_ptr dense_r;
    tensor_storage_ptr dense_i;
    if (!make_complex_tensors(dtype, 3, 3, dense, &dense_r, &dense_i))
        return false;
    if (!tensor_complex_eig(dense_r, dense_i, &values_real, &values_imag,
                            &vectors_real, &vectors_imag, &error)) {
        std::fprintf(stderr, "complex_eig dense fallback failed: %s\n",
                     error.message.c_str());
        return false;
    }
    for (std::size_t col = 0; col < 3; ++col) {
        const complex lambda(tensor_read_double(*values_real, col),
                             tensor_read_double(*values_imag, col));
        for (std::size_t row = 0; row < 3; ++row) {
            complex sum(0.0, 0.0);
            for (std::size_t k = 0; k < 3; ++k) {
                const complex entry(
                    tensor_read_double(*vectors_real, k * 3 + col),
                    tensor_read_double(*vectors_imag, k * 3 + col));
                sum += dense[row * 3 + k] * entry;
            }
            const complex entry(
                tensor_read_double(*vectors_real, row * 3 + col),
                tensor_read_double(*vectors_imag, row * 3 + col));
            const complex rhs = lambda * entry;
            if (!close_enough(sum.real(), rhs.real(), epsilon * 100.0) ||
                !close_enough(sum.imag(), rhs.imag(), epsilon * 100.0)) {
                std::fprintf(stderr,
                             "complex_eig dense reconstruction mismatch\n");
                return false;
            }
        }
    }
    return true;
}

bool check_complex_linalg() {
    if (!check_complex_linalg_one(TENSOR_F64, 1e-9) ||
        !check_complex_linalg_one(TENSOR_F32, 1e-3))
        return false;

    tensor_error error;
    tensor_storage_ptr zero_r;
    tensor_storage_ptr zero_i;
    if (!make_complex_tensors(TENSOR_F64, 2, 2,
                              {std::complex<double>(0.0, 0.0),
                               std::complex<double>(0.0, 0.0),
                               std::complex<double>(0.0, 0.0),
                               std::complex<double>(0.0, 0.0)},
                              &zero_r, &zero_i))
        return false;
    tensor_storage_ptr identity_r;
    tensor_storage_ptr identity_i;
    if (!make_complex_tensors(TENSOR_F64, 2, 2,
                              {std::complex<double>(1.0, 0.0),
                               std::complex<double>(0.0, 0.0),
                               std::complex<double>(0.0, 0.0),
                               std::complex<double>(1.0, 0.0)},
                              &identity_r, &identity_i))
        return false;
    tensor_storage_ptr out_real;
    tensor_storage_ptr out_imag;
    if (tensor_complex_solve(zero_r, zero_i, identity_r, identity_i,
                             &out_real, &out_imag, &error) ||
        error.kind != "linalg.singular") {
        std::fprintf(stderr, "complex_solve singular error mismatch\n");
        return false;
    }
    if (tensor_complex_inverse(zero_r, zero_i, &out_real, &out_imag,
                               &error) ||
        error.kind != "linalg.singular") {
        std::fprintf(stderr, "complex_inverse singular error mismatch\n");
        return false;
    }
    tensor_storage_ptr non_square_r;
    tensor_storage_ptr non_square_i;
    if (!make_complex_tensors(TENSOR_F64, 2, 3,
                              {std::complex<double>(1.0, 0.0),
                               std::complex<double>(0.0, 0.0),
                               std::complex<double>(0.0, 0.0),
                               std::complex<double>(0.0, 0.0),
                               std::complex<double>(0.0, 0.0),
                               std::complex<double>(0.0, 0.0)},
                              &non_square_r, &non_square_i) ||
        tensor_complex_det(non_square_r, non_square_i, &out_real, &out_imag,
                           &error) ||
        error.kind != "linalg.not_square") {
        std::fprintf(stderr, "complex_det non-square error mismatch\n");
        return false;
    }
    tensor_storage_ptr empty_r;
    tensor_storage_ptr empty_i;
    if (!make_complex_tensors(TENSOR_F64, 0, 0, {}, &empty_r, &empty_i) ||
        !tensor_complex_det(empty_r, empty_i, &out_real, &out_imag, &error) ||
        !close_enough(tensor_read_double(*out_real, 0), 1.0, 1e-12) ||
        !close_enough(tensor_read_double(*out_imag, 0), 0.0, 1e-12)) {
        std::fprintf(stderr, "complex_det empty error mismatch\n");
        return false;
    }
    return true;
}

} // namespace

int main() {
    const std::size_t sizes[] = {0, 1, 2, 3, 4, 5, 7, 8, 9, 17, 33};
    for (std::size_t count : sizes) {
        if (!check_binary_f32(count) || !check_binary_f64(count) ||
            !check_reductions(count)) {
            std::fprintf(stderr, "tensor kernel test failed at size %zu\n",
                         count);
            return 1;
        }
    }
    struct check_entry {
        const char *name;
        bool (*run)();
    };
    const check_entry checks[] = {
        {"matmul_f64", check_matmul_f64},
        {"unsigned_kernels", check_unsigned_kernels},
        {"integer_elementwise_kernels", check_integer_elementwise_kernels},
        {"depthwise_conv_kernels", check_depthwise_conv_kernels},
        {"integer_scale_kernels", check_integer_scale_kernels},
        {"unary_kernels", check_unary_kernels},
        {"t2_math_kernels", check_t2_kernels},
        {"t1_mask_kernels", check_t1_kernels},
        {"t3_nonzero_kernels", check_t3_nonzero_kernels},
        {"parallel_matmul", check_parallel_matmul},
        {"parallel_integer_matmul", check_parallel_integer_matmul},
        {"signed_reductions", check_signed_reductions},
        {"thread_config", check_thread_config},
        {"cache_topology", check_cache_topology},
        {"complex_kernels", check_complex_kernels},
        {"jacobi_kernels", check_jacobi_kernels},
        {"low_precision_kernels", check_low_precision_kernels},
        {"quantization_kernels", check_quantization_kernels},
        {"lu_det", check_lu_det},
        {"lu_solve", check_lu_solve},
        {"lu_inverse", check_lu_inverse},
        {"lu_invalid", check_lu_invalid},
        {"identity_diag", check_identity_diag},
        {"tensor_op_registry", check_tensor_op_registry},
        {"eigh", check_eigh},
        {"eig", check_eig},
        {"complex_linalg", check_complex_linalg},
    };
    for (const check_entry &entry : checks) {
        if (!entry.run()) {
            std::fprintf(stderr, "tensor kernel test failed: %s\n",
                         entry.name);
            return 1;
        }
    }
    std::printf("tensor kernel tests passed\n");
    return 0;
}
