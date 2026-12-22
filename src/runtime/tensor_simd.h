#ifndef SKI_TENSOR_SIMD_H_
#define SKI_TENSOR_SIMD_H_

#include <cstddef>
#include <cstdint>

/* Runtime-selected AVX2 kernels for contiguous f32/f64 tensors.  The scalar
 * implementations live in tensor.cpp; these entry points are called only when
 * tensor_simd_avx2_enabled() is true. */

bool tensor_simd_avx2_enabled();

void tensor_simd_add_f32(const float *a, const float *b, float *out,
                         std::size_t count);
void tensor_simd_add_f64(const double *a, const double *b, double *out,
                         std::size_t count);
void tensor_simd_sub_f32(const float *a, const float *b, float *out,
                         std::size_t count);
void tensor_simd_sub_f64(const double *a, const double *b, double *out,
                         std::size_t count);
void tensor_simd_mul_f32(const float *a, const float *b, float *out,
                         std::size_t count);
void tensor_simd_mul_f64(const double *a, const double *b, double *out,
                         std::size_t count);
void tensor_simd_div_f32(const float *a, const float *b, float *out,
                         std::size_t count);
void tensor_simd_div_f64(const double *a, const double *b, double *out,
                         std::size_t count);
void tensor_simd_scale_f32(const float *a, float factor, float *out,
                           std::size_t count);
void tensor_simd_scale_f64(const double *a, double factor, double *out,
                           std::size_t count);

double tensor_simd_sum_f32(const float *a, std::size_t count);
double tensor_simd_sum_f64(const double *a, std::size_t count);
double tensor_simd_min_f32(const float *a, std::size_t count);
double tensor_simd_min_f64(const double *a, std::size_t count);
double tensor_simd_max_f32(const float *a, std::size_t count);
double tensor_simd_max_f64(const double *a, std::size_t count);
void tensor_simd_matmul_f32(const float *a, const float *b, float *out,
                            std::size_t m, std::size_t k, std::size_t n);
void tensor_simd_matmul_f64(const double *a, const double *b, double *out,
                            std::size_t m, std::size_t k, std::size_t n);
void tensor_simd_matmul_i8(const std::int8_t *a, const std::int8_t *b,
                           std::int32_t *out, std::size_t m, std::size_t k,
                           std::size_t n);
void tensor_simd_matmul_f16(const std::uint16_t *a, const std::uint16_t *b,
                            std::uint16_t *out, std::size_t m, std::size_t k,
                            std::size_t n);
void tensor_simd_matmul_bf16(const std::uint16_t *a,
                             const std::uint16_t *b, std::uint16_t *out,
                             std::size_t m, std::size_t k, std::size_t n);
void tensor_simd_binary_f16(const std::uint16_t *a, const std::uint16_t *b,
                            std::uint16_t *out, std::size_t count, int op);
void tensor_simd_binary_bf16(const std::uint16_t *a, const std::uint16_t *b,
                             std::uint16_t *out, std::size_t count, int op);
void tensor_simd_scale_f16(const std::uint16_t *a, float factor,
                           std::uint16_t *out, std::size_t count);
void tensor_simd_scale_bf16(const std::uint16_t *a, float factor,
                            std::uint16_t *out, std::size_t count);
double tensor_simd_sum_f16(const std::uint16_t *a, std::size_t count);
double tensor_simd_sum_bf16(const std::uint16_t *a, std::size_t count);
double tensor_simd_min_f16(const std::uint16_t *a, std::size_t count);
double tensor_simd_min_bf16(const std::uint16_t *a, std::size_t count);
double tensor_simd_max_f16(const std::uint16_t *a, std::size_t count);
double tensor_simd_max_bf16(const std::uint16_t *a, std::size_t count);

/* Unsigned integer kernels.  The scalar fallbacks run when AVX2 is not
 * available or SKI_SIMD_LEVEL=scalar. */
std::uint64_t tensor_simd_sum_u8(const std::uint8_t *a, std::size_t count);
std::uint64_t tensor_simd_sum_u16(const std::uint16_t *a, std::size_t count);
std::uint64_t tensor_simd_sum_u32(const std::uint32_t *a, std::size_t count);
std::uint64_t tensor_simd_min_u8(const std::uint8_t *a, std::size_t count);
std::uint64_t tensor_simd_min_u16(const std::uint16_t *a, std::size_t count);
std::uint64_t tensor_simd_min_u32(const std::uint32_t *a, std::size_t count);
std::uint64_t tensor_simd_max_u8(const std::uint8_t *a, std::size_t count);
std::uint64_t tensor_simd_max_u16(const std::uint16_t *a, std::size_t count);
std::uint64_t tensor_simd_max_u32(const std::uint32_t *a, std::size_t count);
void tensor_simd_matmul_u8(const std::uint8_t *a, const std::uint8_t *b,
                           std::int32_t *out, std::size_t m, std::size_t k,
                           std::size_t n);

/* Complex kernels.  `count` is the number of complex elements; buffers hold
 * 2 * count interleaved real/imaginary components.  Arrays are contiguous. */
void tensor_simd_add_c64(const float *a, const float *b, float *out,
                         std::size_t count);
void tensor_simd_sub_c64(const float *a, const float *b, float *out,
                         std::size_t count);
void tensor_simd_mul_c64(const float *a, const float *b, float *out,
                         std::size_t count);
void tensor_simd_div_c64(const float *a, const float *b, float *out,
                         std::size_t count);
void tensor_simd_add_c128(const double *a, const double *b, double *out,
                          std::size_t count);
void tensor_simd_sub_c128(const double *a, const double *b, double *out,
                          std::size_t count);
void tensor_simd_mul_c128(const double *a, const double *b, double *out,
                          std::size_t count);
void tensor_simd_div_c128(const double *a, const double *b, double *out,
                          std::size_t count);
void tensor_simd_scale_c64(const float *a, float factor, float *out,
                           std::size_t count);
void tensor_simd_scale_c128(const double *a, double factor, double *out,
                            std::size_t count);
void tensor_simd_conj_c64(const float *a, float *out, std::size_t count);
void tensor_simd_conj_c128(const double *a, double *out, std::size_t count);
bool tensor_simd_any_zero_denom_c64(const float *b, std::size_t count);
bool tensor_simd_any_zero_denom_c128(const double *b, std::size_t count);
void tensor_simd_from_parts_c64(const float *real, const float *imag,
                                float *out, std::size_t count);
void tensor_simd_from_parts_c128(const double *real, const double *imag,
                                 double *out, std::size_t count);
void tensor_simd_real_part_c64(const float *a, float *out, std::size_t count);
void tensor_simd_real_part_c128(const double *a, double *out,
                                std::size_t count);
void tensor_simd_imag_part_c64(const float *a, float *out, std::size_t count);
void tensor_simd_imag_part_c128(const double *a, double *out,
                                std::size_t count);
void tensor_simd_matmul_c64(const float *a, const float *b, float *out,
                            std::size_t m, std::size_t k, std::size_t n);
void tensor_simd_matmul_c128(const double *a, const double *b, double *out,
                             std::size_t m, std::size_t k, std::size_t n);

/* Contiguous f64 Jacobi kernels: fused column/row dot products and in-place
 * pair rotation (x' = c*x - s*y, y' = s*x + c*y). */
void tensor_simd_jacobi_dots_f64(const double *x, const double *y,
                                 std::size_t count, double *xx, double *yy,
                                 double *xy);
void tensor_simd_jacobi_rotate_f64(double *x, double *y, std::size_t count,
                                   double c, double s);

#endif
