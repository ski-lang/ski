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

/* Exact unary transforms (abs / sqrt): results are bit-identical to the
 * scalar reference.  `op` is a tensor_unary_op value. */
void tensor_simd_unary_f32(const float *a, float *out, std::size_t count,
                           int op);
void tensor_simd_unary_f64(const double *a, double *out, std::size_t count,
                           int op);
/* Transcendental transforms: polynomial approximations within a small
 * relative error (see docs/stdlib.md) of the scalar libm reference. */
void tensor_simd_exp_f32(const float *a, float *out, std::size_t count);
void tensor_simd_log_f32(const float *a, float *out, std::size_t count);
void tensor_simd_exp_f64(const double *a, double *out, std::size_t count);
void tensor_simd_log_f64(const double *a, double *out, std::size_t count);

void tensor_simd_tanh_f32(const float *a, float *out, std::size_t count);
void tensor_simd_tanh_f64(const double *a, double *out, std::size_t count);
void tensor_simd_sin_f32(const float *a, float *out, std::size_t count);
void tensor_simd_sin_f64(const double *a, double *out, std::size_t count);
void tensor_simd_cos_f32(const float *a, float *out, std::size_t count);
void tensor_simd_cos_f64(const double *a, double *out, std::size_t count);

/* Clamp with optional bounds, same NaN handling as the scalar loop. */
void tensor_simd_clamp_f32(const float *a, float *out, std::size_t count,
                           bool has_min, float min_value,
                           bool has_max, float max_value);
void tensor_simd_clamp_f64(const double *a, double *out, std::size_t count,
                           bool has_min, double min_value,
                           bool has_max, double max_value);

/* T2 elementwise math extensions.  `op` is tensor_math_unary_op or
 * tensor_math_binary_op.  Exact rounding/sign/min/max kernels match the
 * scalar reference; exp2/log2/log10 use polynomial approximations within
 * the same documented relative error as exp/log.  fmod/remainder stay on the
 * scalar path. */
void tensor_simd_math_unary_f32(const float *a, float *out,
                                std::size_t count, int op);
void tensor_simd_math_unary_f64(const double *a, double *out,
                                std::size_t count, int op);
void tensor_simd_math_binary_f32(const float *a, const float *b, float *out,
                                 std::size_t count, int op);
void tensor_simd_math_binary_f64(const double *a, const double *b,
                                 double *out, std::size_t count, int op);

/* T1 comparison/logical/classification ops.  `op` is tensor_compare_op,
 * tensor_logical_binary_op or tensor_fp_check_op.  Output is a dense u8
 * mask with values 0/1. */
void tensor_simd_compare_f32(const float *a, const float *b,
                             unsigned char *out, std::size_t count, int op);
void tensor_simd_compare_f64(const double *a, const double *b,
                             unsigned char *out, std::size_t count, int op);
void tensor_simd_logical_binary_f32(const float *a, const float *b,
                                    unsigned char *out, std::size_t count,
                                    int op);
void tensor_simd_logical_binary_f64(const double *a, const double *b,
                                    unsigned char *out, std::size_t count,
                                    int op);
void tensor_simd_logical_binary_u8(const std::uint8_t *a,
                                   const std::uint8_t *b,
                                   unsigned char *out, std::size_t count,
                                   int op);
void tensor_simd_logical_not_f32(const float *a, unsigned char *out,
                                 std::size_t count);
void tensor_simd_logical_not_f64(const double *a, unsigned char *out,
                                 std::size_t count);
void tensor_simd_logical_not_u8(const std::uint8_t *a, unsigned char *out,
                                std::size_t count);
void tensor_simd_fp_check_f32(const float *a, unsigned char *out,
                              std::size_t count, int op);
void tensor_simd_fp_check_f64(const double *a, unsigned char *out,
                              std::size_t count, int op);

/* T3 any/all/count_nonzero helpers.  The full reduction returns the number
 * of nonzero elements (NaN counts as nonzero; -0.0 does not).  Axis helpers
 * fill `counts` with per-lane counts for a contiguous
 * [outer, axis, inner] layout. */
std::uint64_t tensor_simd_count_nonzero_f32(const float *a,
                                            std::size_t count);
std::uint64_t tensor_simd_count_nonzero_f64(const double *a,
                                            std::size_t count);
std::uint64_t tensor_simd_count_nonzero_u8(const std::uint8_t *a,
                                           std::size_t count);
void tensor_simd_count_nonzero_axis_f32(const float *a,
                                        std::uint64_t *counts,
                                        std::size_t outer,
                                        std::size_t axis,
                                        std::size_t inner);
void tensor_simd_count_nonzero_axis_f64(const double *a,
                                        std::uint64_t *counts,
                                        std::size_t outer,
                                        std::size_t axis,
                                        std::size_t inner);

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
void tensor_simd_matmul_i8_scaled_f32(
    const std::int8_t *a, const std::int8_t *b, float *out, std::size_t m,
    std::size_t k, std::size_t n, const double *scales, const double *bias,
    bool column_scale);
void tensor_simd_matmul_i8_scaled_f64(
    const std::int8_t *a, const std::int8_t *b, double *out, std::size_t m,
    std::size_t k, std::size_t n, const double *scales, const double *bias,
    bool column_scale);
void tensor_simd_depthwise_conv_i8_scaled_f32(
    const std::int8_t *x, const std::int8_t *weight, float *out,
    std::size_t batches, std::size_t channels, std::size_t height,
    std::size_t width, std::size_t kernel_h, std::size_t kernel_w,
    std::size_t padding, std::size_t dilation, std::size_t out_h,
    std::size_t out_w, const double *scales, const double *bias);
void tensor_simd_depthwise_conv_i8_scaled_f64(
    const std::int8_t *x, const std::int8_t *weight, double *out,
    std::size_t batches, std::size_t channels, std::size_t height,
    std::size_t width, std::size_t kernel_h, std::size_t kernel_w,
    std::size_t padding, std::size_t dilation, std::size_t out_h,
    std::size_t out_w, const double *scales, const double *bias);
bool tensor_simd_matmul_i16(const std::int16_t *a, const std::int16_t *b,
                            std::int16_t *out, std::size_t m, std::size_t k,
                            std::size_t n);
/* Attention backward: dQ / dK / dV from the forward output and its
 * gradient.  mask and bias are optional [Sq, Sk] doubles. */
void tensor_simd_attention_backward_f32(
    const float *q, const float *k, const float *v,
    const float *output, const float *grad_output,
    const double *mask, const double *bias, float *dq, float *dk,
    float *dv, std::size_t batches, std::size_t q_len,
    std::size_t k_len, std::size_t dim, std::size_t v_dim,
    float scale, bool causal, std::int64_t causal_offset);
void tensor_simd_attention_backward_f64(
    const double *q, const double *k, const double *v,
    const double *output, const double *grad_output,
    const double *mask, const double *bias, double *dq, double *dk,
    double *dv, std::size_t batches, std::size_t q_len,
    std::size_t k_len, std::size_t dim, std::size_t v_dim,
    double scale, bool causal, std::int64_t causal_offset);

/* matmul followed by an optional bias add and relu (activation == 1),
 * fused into the output store of the f32/f64 kernels. */
void tensor_simd_matmul_f32_epilogue(const float *a, const float *b,
                                    float *out, std::size_t m,
                                    std::size_t k, std::size_t n,
                                    const float *bias,
                                    int activation);
void tensor_simd_matmul_f64_epilogue(const double *a, const double *b,
                                    double *out, std::size_t m,
                                    std::size_t k, std::size_t n,
                                    const double *bias,
                                    int activation);

/* Tiled attention (online softmax) over [B, Sq, D] x [B, Sk, D];
 * mask is an optional [Sq, Sk] keep/drop matrix as doubles. */
void tensor_simd_attention_f32(
    const float *q, const float *k, const float *v,
    const double *mask, const double *bias, float *out,
    std::size_t batches,
    std::size_t sq, std::size_t sk, std::size_t dim,
    std::size_t v_dim, float scale, bool causal,
    std::int64_t causal_offset);
void tensor_simd_attention_f64(
    const double *q, const double *k, const double *v,
    const double *mask, const double *bias, double *out,
    std::size_t batches,
    std::size_t sq, std::size_t sk, std::size_t dim,
    std::size_t v_dim, double scale, bool causal,
    std::int64_t causal_offset);

/* i32 matmul with exact i64 accumulation; false on overflow. */
bool tensor_simd_matmul_i32(const std::int32_t *a,
                            const std::int32_t *b, std::int32_t *out,
                            std::size_t m, std::size_t k,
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
std::int64_t tensor_simd_sum_i8(
    const std::int8_t *a, std::size_t count);
std::int64_t tensor_simd_sum_i16(
    const std::int16_t *a, std::size_t count);
std::int64_t tensor_simd_sum_i32(
    const std::int32_t *a, std::size_t count);
std::int64_t tensor_simd_min_i8(
    const std::int8_t *a, std::size_t count);
std::int64_t tensor_simd_min_i16(
    const std::int16_t *a, std::size_t count);
std::int64_t tensor_simd_min_i32(
    const std::int32_t *a, std::size_t count);
std::int64_t tensor_simd_max_i8(
    const std::int8_t *a, std::size_t count);
std::int64_t tensor_simd_max_i16(
    const std::int16_t *a, std::size_t count);
std::int64_t tensor_simd_max_i32(
    const std::int32_t *a, std::size_t count);

/* dst = dst * self_factor + other * other_factor, in place. */
void tensor_simd_lerp_f32(float *dst, const float *other,
                         float self_factor, float other_factor,
                         std::size_t count);
void tensor_simd_lerp_f64(double *dst, const double *other,
                         double self_factor, double other_factor,
                         std::size_t count);

/* out = a * b + c and out = a * factor + addend; uses FMA when the
 * CPU supports it (results may differ from the scalar order by a
 * rounding step). */
void tensor_simd_mul_add_f32(const float *a, const float *b,
                             const float *c, float *out,
                             std::size_t count);
void tensor_simd_mul_add_f64(const double *a, const double *b,
                             const double *c, double *out,
                             std::size_t count);
void tensor_simd_scale_add_f32(const float *a, float factor,
                               float addend, float *out,
                               std::size_t count);
void tensor_simd_scale_add_f64(const double *a, double factor,
                               double addend, double *out,
                               std::size_t count);

/* Sum of squares, for norms and RMS computations. */
double tensor_simd_sum_squares_f32(const float *a, std::size_t count);
double tensor_simd_sum_squares_f64(const double *a, std::size_t count);

void tensor_simd_matmul_u8(const std::uint8_t *a, const std::uint8_t *b,
                           std::int32_t *out, std::size_t m, std::size_t k,
                           std::size_t n);

/* Integer elementwise kernels.  `op` is tensor_binary_kind (ADD/SUB/MUL);
 * return false on overflow so callers can raise tensor.overflow. */
bool tensor_simd_binary_i8(const std::int8_t *a, const std::int8_t *b,
                           std::int8_t *out, std::size_t count, int op);
bool tensor_simd_binary_u8(const std::uint8_t *a, const std::uint8_t *b,
                           std::uint8_t *out, std::size_t count, int op);
bool tensor_simd_scale_i8(const std::int8_t *a, std::int8_t *out,
                          std::size_t count, std::int64_t factor);
bool tensor_simd_scale_u8(const std::uint8_t *a, std::uint8_t *out,
                          std::size_t count, std::int64_t factor);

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

/* Quantization/dequantization kernels.  Quantization uses double-precision
 * scaling/rounding to match the scalar tensor implementation. */
double tensor_simd_max_abs_f32(const float *a, std::size_t count);
double tensor_simd_max_abs_f64(const double *a, std::size_t count);
void tensor_simd_max_abs_axis_f32(const float *a, std::size_t outer,
                                  std::size_t axis, double *max_out);
void tensor_simd_max_abs_axis_f64(const double *a, std::size_t outer,
                                  std::size_t axis, double *max_out);
void tensor_simd_quantize_i8_f32(const float *a, std::int8_t *out,
                                 std::size_t count, double scale, int qmax);
void tensor_simd_quantize_i8_f64(const double *a, std::int8_t *out,
                                 std::size_t count, double scale, int qmax);
void tensor_simd_quantize_i8_axis_f32(const float *a, std::int8_t *out,
                                      std::size_t outer, std::size_t axis,
                                      const double *scales, int qmax);
void tensor_simd_quantize_i8_axis_f64(const double *a, std::int8_t *out,
                                      std::size_t outer, std::size_t axis,
                                      const double *scales, int qmax);
void tensor_simd_dequantize_i8_f32(const std::int8_t *a, float *out,
                                   std::size_t count, double scale);
void tensor_simd_dequantize_i8_f64(const std::int8_t *a, double *out,
                                   std::size_t count, double scale);
void tensor_simd_dequantize_i32_f32(const std::int32_t *a, float *out,
                                    std::size_t count, double scale);
void tensor_simd_dequantize_i32_f64(const std::int32_t *a, double *out,
                                    std::size_t count, double scale);
void tensor_simd_dequantize_axis_i8_f32(const std::int8_t *a, float *out,
                                        std::size_t outer, std::size_t axis,
                                        const double *scales);
void tensor_simd_dequantize_axis_i8_f64(const std::int8_t *a, double *out,
                                        std::size_t outer, std::size_t axis,
                                        const double *scales);
void tensor_simd_dequantize_axis_i32_f32(const std::int32_t *a, float *out,
                                         std::size_t outer, std::size_t axis,
                                         const double *scales);
void tensor_simd_dequantize_axis_i32_f64(const std::int32_t *a, double *out,
                                         std::size_t outer, std::size_t axis,
                                         const double *scales);
void tensor_simd_scale_bias_i32_f32(const std::int32_t *a, float *out,
                                    std::size_t count, double scale,
                                    double bias, bool has_bias);
void tensor_simd_scale_bias_i32_f64(const std::int32_t *a, double *out,
                                    std::size_t count, double scale,
                                    double bias, bool has_bias);
void tensor_simd_scale_bias_i32_cols_f32(const std::int32_t *a, float *out,
                                         std::size_t rows, std::size_t cols,
                                         const double *scales,
                                         const double *bias);
void tensor_simd_scale_bias_i32_cols_f64(const std::int32_t *a, double *out,
                                         std::size_t rows, std::size_t cols,
                                         const double *scales,
                                         const double *bias);

#endif
