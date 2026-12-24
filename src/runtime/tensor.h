#ifndef SKI_TENSOR_H_
#define SKI_TENSOR_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "float16.h"
#include "ski_tensor_view.h"

/* Runtime tensor storage.  This header is intentionally independent of the
 * interpreter and builtin layers: a tensor is a plain value with a shared,
 * copy-on-write payload, similar to bytes. */

/* Maximum supported tensor rank.  This covers mainstream ML inference
 * tensors (scalars through 5-D video / 3-D convolution, with headroom);
 * higher-dimensional data should be reshaped or split into lower-rank
 * tensors. */
inline constexpr std::size_t kMaxTensorRank = 8;

enum tensor_dtype {
    TENSOR_F32 = 0,
    TENSOR_F64,
    TENSOR_I32,
    TENSOR_I64,
    /* Append-only: existing numeric values are part of the plugin ABI. */
    TENSOR_C64,
    TENSOR_C128,
    TENSOR_I8,
    TENSOR_F16,
    TENSOR_BF16,
    /* Appended low-precision integer dtype; existing values stay stable. */
    TENSOR_I16,
    /* Appended unsigned integer dtypes; existing values stay stable. */
    TENSOR_U8,
    TENSOR_U16,
    TENSOR_U32
};

const char *tensor_dtype_name(tensor_dtype dtype);
bool tensor_dtype_parse(const char *name, tensor_dtype *out);
std::size_t tensor_dtype_size(tensor_dtype dtype);
bool tensor_dtype_is_complex(tensor_dtype dtype);


/* Structured validation error.  `kind` is the public Ski error kind and
 * `message` is the human-readable detail. */
struct tensor_error {
    std::string kind;
    std::string message;

    void set(const char *kind_, const std::string &message_) {
        kind = kind_ ? kind_ : "tensor.error";
        message = message_;
    }
    bool failed() const { return !kind.empty(); }
};

/* Element counts are always computed with overflow checks.  Rank 0 has one
 * element; any zero dimension makes the tensor empty.  Maximum rank is
 * kMaxTensorRank. */
bool tensor_numel(const std::vector<std::size_t> &shape, std::size_t *out,
                  tensor_error *error);
bool tensor_strides(const std::vector<std::size_t> &shape, tensor_dtype dtype,
                    std::vector<std::size_t> *out, tensor_error *error);

/* Device placement is part of a tensor value.  `provider` names a backend
 * device family ("cpu", "cuda", ...); `index` is a concrete device number.
 * `index == -1` only appears while parsing the family selector "cuda";
 * concrete devices always carry a non-negative index. */
struct tensor_device_id {
    std::string provider = "cpu";
    int index = 0;
};

inline bool tensor_device_is_cpu(const tensor_device_id &device) {
    return device.provider == "cpu";
}

std::string tensor_device_name(const tensor_device_id &device);
bool tensor_device_parse(const std::string &text, bool allow_family,
                         tensor_device_id *out, tensor_error *error);

/* Shared tensor storage buffer.  CPU buffers own a host allocation through
 * `owner`; future device buffers carry an opaque device allocation in
 * `device_memory`.  `bytes()` never synchronizes device memory. */
struct tensor_buffer {
    std::size_t nbytes = 0;
    tensor_device_id device;
    bool readonly = false;
    std::shared_ptr<void> owner;
    unsigned char *host_memory = nullptr;
    void *device_memory = nullptr;

    bool host_accessible() const;
    bool writable() const { return host_accessible() && !readonly; }
    const unsigned char *host_data() const;
    unsigned char *host_data();
    void *opaque_data() const;

    static std::shared_ptr<tensor_buffer> allocate(
        std::size_t nbytes, const tensor_device_id &device,
        tensor_error *error);
    static std::shared_ptr<tensor_buffer> wrap_host(
        std::size_t nbytes, const tensor_device_id &device,
        std::shared_ptr<void> owner, unsigned char *host_memory,
        bool readonly, tensor_error *error);
    static std::shared_ptr<tensor_buffer> wrap_device(
        std::size_t nbytes, const tensor_device_id &device,
        std::shared_ptr<void> owner, void *device_memory, bool readonly,
        tensor_error *error);
};

struct tensor_storage {
    tensor_dtype dtype;
    std::vector<std::size_t> shape;
    std::vector<std::size_t> strides; /* element strides, row-major */
    std::size_t offset;               /* byte offset into `buffer` */
    std::size_t nbytes;               /* logical byte extent of `buffer` */
    std::shared_ptr<tensor_buffer> buffer;
    tensor_device_id device;

    tensor_storage(tensor_dtype dtype_, std::vector<std::size_t> shape_);
    tensor_storage(tensor_dtype dtype_, std::vector<std::size_t> shape_,
                   std::vector<std::size_t> strides_, std::size_t offset_,
                   std::size_t nbytes_,
                   std::shared_ptr<tensor_buffer> buffer_,
                   const tensor_device_id &device_ = {});

    std::size_t rank() const { return shape.size(); }
    std::size_t count() const;
    std::size_t itemsize() const { return tensor_dtype_size(dtype); }
    bool is_contiguous() const;
    bool host_accessible() const {
        return buffer && buffer->host_accessible();
    }
    bool host_writable() const {
        return buffer && buffer->writable();
    }
    bool empty() const { return count() == 0; }

    /* Host-only byte accessors.  They return nullptr for non-host buffers
     * and never synchronize device memory.  Host-observation entry points
     * must transfer/synchronize first (or report `tensor.device_unavailable`). */
    const unsigned char *host_bytes() const;
    unsigned char *host_bytes();

    /* Logical row-major index -> byte offset in the shared buffer. */
    bool flat_byte_offset(std::size_t flat, std::size_t *out) const;
};

using tensor_storage_ptr = std::shared_ptr<tensor_storage>;

tensor_storage_ptr tensor_new_storage(
    tensor_dtype dtype, const std::vector<std::size_t> &shape,
    tensor_error *error, const tensor_device_id &device = {});
/* `offset` is an absolute byte offset into the shared buffer. */
tensor_storage_ptr tensor_make_view(
    const tensor_storage_ptr &base, std::vector<std::size_t> shape,
    std::vector<std::size_t> strides, std::size_t offset,
    tensor_error *error);
/* Always allocates a fresh dense buffer so mutations never touch the source. */
tensor_storage_ptr tensor_contiguous_copy(const tensor_storage_ptr &src,
                                          tensor_error *error);
tensor_storage_ptr tensor_astype_copy(const tensor_storage_ptr &src,
                                      tensor_dtype dtype,
                                      tensor_error *error);

/* Shared views used by the M2 layout primitives. */
tensor_storage_ptr tensor_slice_view(const tensor_storage_ptr &base,
                                     std::size_t dim, std::size_t start,
                                     std::size_t stop, tensor_error *error);
/* Strided view: keeps every `step`-th element of [start, stop). */
tensor_storage_ptr tensor_slice_step_view(const tensor_storage_ptr &base,
                                          std::size_t dim, std::size_t start,
                                          std::size_t stop, std::size_t step,
                                          tensor_error *error);
/* Dense copy in reverse: [stop-1, stop-1-step, ... >= start]. */
tensor_storage_ptr tensor_slice_reverse_copy(
    const tensor_storage_ptr &base, std::size_t dim, std::size_t start,
    std::size_t stop, std::size_t step, tensor_error *error);
tensor_storage_ptr tensor_transpose_view(const tensor_storage_ptr &base,
                                         tensor_error *error);
tensor_storage_ptr tensor_reshape_view(
    const tensor_storage_ptr &base, const std::vector<std::size_t> &shape,
    tensor_error *error);

/* M3 elementwise and reduction kernels. */
enum tensor_binary_kind {
    TENSOR_ADD = 0,
    TENSOR_SUB,
    TENSOR_MUL,
    TENSOR_DIV
};

enum tensor_reduction_op {
    TENSOR_SUM = 0,
    TENSOR_MEAN,
    TENSOR_MIN,
    TENSOR_MAX
};

struct tensor_number {
    bool is_int = false;
    double real = 0.0;
    std::int64_t integer = 0;
};

bool tensor_binary_op(const tensor_storage_ptr &a, const tensor_storage_ptr &b,
                      tensor_binary_kind op, tensor_storage_ptr *out,
                      tensor_error *error);
bool tensor_neg(const tensor_storage_ptr &a, tensor_storage_ptr *out,
                tensor_error *error);
bool tensor_scale(const tensor_storage_ptr &a, double factor,
                  bool factor_is_int, std::int64_t int_factor,
                  tensor_storage_ptr *out, tensor_error *error);
/* Fill `a` in place when it owns a contiguous buffer; otherwise replace `a`
 * with a fresh filled storage. */
bool tensor_fill_in_place(tensor_storage_ptr &a, double value,
                         bool value_is_int, std::int64_t int_value,
                         tensor_error *error);
bool tensor_add_assign(tensor_storage_ptr &a, const tensor_storage_ptr &b,
                       tensor_error *error);
bool tensor_sub_assign(tensor_storage_ptr &a, const tensor_storage_ptr &b,
                       tensor_error *error);
bool tensor_mul_assign(tensor_storage_ptr &a, const tensor_storage_ptr &b,
                       tensor_error *error);
bool tensor_copy_from(tensor_storage_ptr &a, const tensor_storage_ptr &b,
                      tensor_error *error);
bool tensor_div_assign(tensor_storage_ptr &a, const tensor_storage_ptr &b,
                       tensor_error *error);
bool tensor_abs_assign(tensor_storage_ptr &a, tensor_error *error);
bool tensor_clamp_assign(tensor_storage_ptr &a, bool has_min, double min_value,
                         bool has_max, double max_value,
                         tensor_error *error);
bool tensor_scale_assign(tensor_storage_ptr &a, double factor,
                         bool factor_is_int, std::int64_t int_factor,
                         tensor_error *error);
bool tensor_reduce(const tensor_storage_ptr &a, tensor_reduction_op op,
                   tensor_number *out, tensor_error *error);
/* Row-wise log-softmax cross entropy: mean over rows of
 * -(logits[target] - logsumexp(row)). */
/* out = a * b + c and out = a * factor + addend; the SIMD paths use
 * FMA when available, so results sit within one rounding step of
 * the separate operations. */
bool tensor_mul_add(const tensor_storage_ptr &a,
                    const tensor_storage_ptr &b,
                    const tensor_storage_ptr &c,
                    tensor_storage_ptr *out, tensor_error *error);
bool tensor_scale_add(const tensor_storage_ptr &a, double factor,
                      double addend, tensor_storage_ptr *out,
                      tensor_error *error);
/* dst = dst * self_factor + other * other_factor, in place when the
 * destination is uniquely owned. */
bool tensor_lerp_assign(tensor_storage_ptr &dst,
                        const tensor_storage_ptr &other,
                        double self_factor, double other_factor,
                        tensor_error *error);
/* Scaled dot-product attention over [B, Sq, D] x [B, Sk, D] pairs.
 * `mask` is an optional [Sq, Sk] keep/drop matrix (values <= 0
 * block); `causal` blocks keys past the query plus the offset. */
bool tensor_attention(const tensor_storage_ptr &query,
                      const tensor_storage_ptr &key,
                      const tensor_storage_ptr &value,
                      const tensor_storage_ptr &mask,
                      const tensor_storage_ptr &bias,
                      bool has_scale, double scale, bool causal,
                      std::int64_t causal_offset,
                      tensor_storage_ptr *out, tensor_error *error);
/* Backward of tensor_attention: given the forward output and its
 * gradient, produce the query / key / value gradients. */
bool tensor_attention_backward(
    const tensor_storage_ptr &query, const tensor_storage_ptr &key,
    const tensor_storage_ptr &value, const tensor_storage_ptr &output,
    const tensor_storage_ptr &grad_output,
    const tensor_storage_ptr &mask, const tensor_storage_ptr &bias,
    bool has_scale, double scale, bool causal,
    std::int64_t causal_offset, tensor_storage_ptr *grad_query,
    tensor_storage_ptr *grad_key, tensor_storage_ptr *grad_value,
    tensor_error *error);
/* Normalize over the last dimension by its root mean square.
 * weight is rank-1 (length == last dim) or null. */
bool tensor_rms_norm(const tensor_storage_ptr &src, double eps,
                     const tensor_storage_ptr &weight,
                     tensor_storage_ptr *out, tensor_error *error);
/* Sum of squares and maximum absolute value, for norms. */
bool tensor_sum_squares(const tensor_storage_ptr &a,
                        tensor_number *out, tensor_error *error);
bool tensor_max_abs(const tensor_storage_ptr &a, tensor_number *out,
                    tensor_error *error);
/* Normalize over the last dimension.  weight / bias are rank-1
 * (length == last dim); residual is added before normalizing.
 * Any of them may be null. */
bool tensor_layer_norm(const tensor_storage_ptr &src, double eps,
                       const tensor_storage_ptr &weight,
                       const tensor_storage_ptr &bias,
                       const tensor_storage_ptr &residual,
                       tensor_storage_ptr *out, tensor_error *error);
/* matmul with an optional bias add and relu (activation == 1) fused
 * into the output store. */
bool tensor_matmul_epilogue(const tensor_storage_ptr &a,
                            const tensor_storage_ptr &b,
                            const tensor_storage_ptr &bias,
                            int activation, tensor_storage_ptr *out,
                            tensor_error *error);
/* Broadcast a rank-1 bias over the last dimension in one pass. */
bool tensor_add_bias(const tensor_storage_ptr &src,
                     const tensor_storage_ptr &bias,
                     tensor_storage_ptr *out, tensor_error *error);
bool tensor_cross_entropy(const tensor_storage_ptr &logits,
                          const tensor_storage_ptr &targets,
                          tensor_number *out, tensor_error *error);
bool tensor_matmul(const tensor_storage_ptr &a, const tensor_storage_ptr &b,
                   tensor_storage_ptr *out, tensor_error *error);
bool tensor_bmm(const tensor_storage_ptr &a, const tensor_storage_ptr &b,
                tensor_storage_ptr *out, tensor_error *error);
bool tensor_broadcast_to(const tensor_storage_ptr &src,
                         const std::vector<std::size_t> &shape,
                         tensor_storage_ptr *out, tensor_error *error);
bool tensor_concat(const std::vector<tensor_storage_ptr> &inputs,
                   std::size_t dim, tensor_storage_ptr *out,
                   tensor_error *error);
bool tensor_split(const tensor_storage_ptr &src, std::size_t dim,
                  std::size_t parts, std::vector<tensor_storage_ptr> *out,
                  tensor_error *error);
bool tensor_index_select(const tensor_storage_ptr &src,
                         const tensor_storage_ptr &indices, std::size_t dim,
                         tensor_storage_ptr *out, tensor_error *error);

/* Symmetric int8 quantization.  `values` is an i8 tensor with the source
 * shape; `scale` is f64 rank-1 (one element for per-tensor, one per index
 * along `dim` for axis quantization). */
bool tensor_quantize_symmetric(const tensor_storage_ptr &src, int bits,
                               tensor_storage_ptr *values,
                               tensor_storage_ptr *scale, tensor_error *error);
bool tensor_quantize_symmetric_axis(const tensor_storage_ptr &src,
                                    std::size_t dim, int bits,
                                    tensor_storage_ptr *values,
                                    tensor_storage_ptr *scale,
                                    tensor_error *error);

/* Dequantize i8/i32 values with a scalar (count 1) or per-axis f64 scale.
 * `dim` is ignored when the scale has exactly one element. */
bool tensor_dequantize_symmetric(const tensor_storage_ptr &values,
                                 const tensor_storage_ptr &scale, int dim,
                                 tensor_dtype dtype, tensor_storage_ptr *out,
                                 tensor_error *error);

/* im2col layout: [N, C, H, W] -> [N, C*KH*KW, out_h*out_w]. */
bool tensor_unfold2d(const tensor_storage_ptr &src, std::size_t kernel_h,
                     std::size_t kernel_w, std::size_t stride_h,
                     std::size_t stride_w, std::size_t padding,
                     std::size_t dilation, tensor_storage_ptr *out,
                     tensor_error *error);

/* Fused i8 x i8 matmul with per-axis scale and optional bias, producing
 * f32/f64 directly: out[i,j] = (a @ b)[i,j] * scale[j or i] + bias[j or i]. */
bool tensor_matmul_i8_scaled(const tensor_storage_ptr &a,
                             const tensor_storage_ptr &b,
                             const tensor_storage_ptr &scale, int dim,
                             const tensor_storage_ptr &bias,
                             tensor_dtype dtype, tensor_storage_ptr *out,
                             tensor_error *error);

/* Fused i8 convolution: x is [N, C, H, W], weight is
 * [outC, C/groups, KH, KW], scale is scalar or per-outC, bias is optional
 * per-outC; out is [N, outC, out_h, out_w] in f32/f64. */
bool tensor_conv2d_i8_scaled(const tensor_storage_ptr &x,
                             const tensor_storage_ptr &weight,
                             const tensor_storage_ptr &scale,
                             std::size_t stride, std::size_t padding,
                             std::size_t dilation, std::size_t groups,
                             const tensor_storage_ptr &bias,
                             tensor_dtype dtype, tensor_storage_ptr *out,
                             tensor_error *error);

double tensor_read_double(const tensor_storage &storage, std::size_t flat);
/* Complex element access.  Real dtypes read as (value, 0). */
bool tensor_read_pair(const tensor_storage &storage, std::size_t flat,
                      double *real, double *imag);
/* Writes one logical element.  Complex dtypes require write_pair; the scalar
 * helpers write the real component and zero the imaginary component. */
bool tensor_write_double(tensor_storage &storage, std::size_t flat, double value,
                         tensor_error *error);
bool tensor_write_pair(tensor_storage &storage, std::size_t flat, double real,
                       double imag, tensor_error *error);
/* Exact integer write path; float dtypes convert through double. */
bool tensor_write_int64(tensor_storage &storage, std::size_t flat,
                        std::int64_t value, tensor_error *error);
/* Creates a complex tensor from same-shape real parts. */
bool tensor_from_parts(const tensor_storage_ptr &real,
                       const tensor_storage_ptr &imag,
                       tensor_storage_ptr *out, tensor_error *error);
/* Complex/real component extraction; the result is always dense. */
bool tensor_real_part(const tensor_storage_ptr &src, tensor_storage_ptr *out,
                      tensor_error *error);
bool tensor_imag_part(const tensor_storage_ptr &src, tensor_storage_ptr *out,
                      tensor_error *error);
bool tensor_conj(const tensor_storage_ptr &src, tensor_storage_ptr *out,
                 tensor_error *error);

/* M4 axis reductions and layout transforms.  `dim` is always a non-negative
 * axis index; `keepdim` keeps a size-1 axis after reduction. */
enum tensor_axis_op {
    TENSOR_AXIS_SUM = 0,
    TENSOR_AXIS_MEAN,
    TENSOR_AXIS_MIN,
    TENSOR_AXIS_MAX,
    TENSOR_AXIS_ARGMAX,
    TENSOR_AXIS_ARGMIN
};

bool tensor_reduce_axis(const tensor_storage_ptr &src, tensor_axis_op op,
                        std::size_t dim, bool keepdim,
                        tensor_storage_ptr *out, tensor_error *error);
bool tensor_arg_reduce_flat(const tensor_storage_ptr &src, bool want_max,
                            std::int64_t *out, tensor_error *error);
bool tensor_permute_view(const tensor_storage_ptr &src,
                         const std::vector<std::size_t> &axes,
                         tensor_storage_ptr *out, tensor_error *error);
/* An empty `dims` list removes every size-1 axis. */
bool tensor_squeeze_view(const tensor_storage_ptr &src,
                         const std::vector<std::size_t> &dims,
                         tensor_storage_ptr *out, tensor_error *error);
bool tensor_unsqueeze_view(const tensor_storage_ptr &src, std::size_t dim,
                           tensor_storage_ptr *out, tensor_error *error);
bool tensor_slice_multi_view(const tensor_storage_ptr &src,
                             const std::vector<std::size_t> &starts,
                             const std::vector<std::size_t> &stops,
                             tensor_storage_ptr *out, tensor_error *error);
bool tensor_take(const tensor_storage_ptr &src,
                 const std::vector<std::int64_t> &indices,
                 const std::vector<std::size_t> &out_shape,
                 tensor_storage_ptr *out, tensor_error *error);

/* Multi-index scalar read.  Complex dtypes fill `real`/`imag`; real dtypes
 * return `imag = 0`. */
bool tensor_read_at(const tensor_storage_ptr &src,
                    const std::vector<std::size_t> &indices, double *real,
                    double *imag, tensor_error *error);

/* M5 elementwise transforms, serialization and sorting. */
enum tensor_unary_op {
    TENSOR_UNARY_ABS = 0,
    TENSOR_UNARY_SQRT,
    TENSOR_UNARY_EXP,
    TENSOR_UNARY_LOG,
    TENSOR_UNARY_TANH,
    TENSOR_UNARY_SIN,
    TENSOR_UNARY_COS
};

bool tensor_unary(const tensor_storage_ptr &src, tensor_unary_op op,
                  tensor_storage_ptr *out, tensor_error *error);
bool tensor_pow(const tensor_storage_ptr &a, const tensor_storage_ptr &b,
                tensor_storage_ptr *out, tensor_error *error);
bool tensor_atan2(const tensor_storage_ptr &y, const tensor_storage_ptr &x,
                  tensor_storage_ptr *out, tensor_error *error);
bool tensor_where(const tensor_storage_ptr &cond, const tensor_storage_ptr &a,
                  const tensor_storage_ptr &b, tensor_storage_ptr *out,
                  tensor_error *error);
bool tensor_clamp(const tensor_storage_ptr &src, bool has_min, double min_value,
                  bool has_max, double max_value, tensor_storage_ptr *out,
                  tensor_error *error);

/* Sort values and return i64 source indices.  `sort_flat` produces rank-1
 * outputs; `sort_axis` sorts every lane along `dim`. */
bool tensor_sort_flat(const tensor_storage_ptr &src, bool descending,
                      tensor_storage_ptr *values, tensor_storage_ptr *indices,
                      tensor_error *error);
bool tensor_sort_axis(const tensor_storage_ptr &src, std::size_t dim,
                      bool descending, tensor_storage_ptr *values,
                      tensor_storage_ptr *indices, tensor_error *error);

/* Portable little-endian container: magic, version, dtype, rank, shape, then
 * contiguous logical element bytes.  Intended for same-build persistence. */
bool tensor_to_bytes(const tensor_storage_ptr &src, std::string *out,
                     tensor_error *error);
bool tensor_from_bytes(const std::string &data, tensor_storage_ptr *out,
                       tensor_error *error);

/* Raw row-major host buffer conversion without the SKTN container header.
 * Bytes are copied; to_raw_bytes always emits dense logical elements. */
bool tensor_to_raw_bytes(const tensor_storage_ptr &src, std::string *out,
                         tensor_error *error);
bool tensor_from_raw_bytes(const std::string &data,
                           const std::vector<std::size_t> &shape,
                           tensor_dtype dtype, tensor_storage_ptr *out,
                           tensor_error *error);

/* Elementwise comparison/logical/classification operations.  Their output is
 * always a dense u8 mask with values 0 or 1. */
enum tensor_compare_op {
    TENSOR_CMP_EQ = 0,
    TENSOR_CMP_NE,
    TENSOR_CMP_LT,
    TENSOR_CMP_LE,
    TENSOR_CMP_GT,
    TENSOR_CMP_GE
};

bool tensor_compare(const tensor_storage_ptr &a, const tensor_storage_ptr &b,
                    tensor_compare_op op, tensor_storage_ptr *out,
                    tensor_error *error);

enum tensor_logical_binary_op {
    TENSOR_LOGICAL_AND = 0,
    TENSOR_LOGICAL_OR
};

bool tensor_logical_binary(const tensor_storage_ptr &a,
                           const tensor_storage_ptr &b,
                           tensor_logical_binary_op op,
                           tensor_storage_ptr *out, tensor_error *error);
bool tensor_logical_not(const tensor_storage_ptr &src, tensor_storage_ptr *out,
                        tensor_error *error);

enum tensor_fp_check_op {
    TENSOR_FP_ISNAN = 0,
    TENSOR_FP_ISINF,
    TENSOR_FP_ISFINITE
};

bool tensor_fp_check(const tensor_storage_ptr &src, tensor_fp_check_op op,
                     tensor_storage_ptr *out, tensor_error *error);

/* T2 elementwise math extensions. */
enum tensor_math_unary_op {
    TENSOR_MATH_FLOOR = 0,
    TENSOR_MATH_CEIL,
    TENSOR_MATH_ROUND,
    TENSOR_MATH_TRUNC,
    TENSOR_MATH_SIGN,
    TENSOR_MATH_RECIPROCAL,
    TENSOR_MATH_RSQRT,
    TENSOR_MATH_EXP2,
    TENSOR_MATH_LOG2,
    TENSOR_MATH_LOG10
};

bool tensor_math_unary(const tensor_storage_ptr &src,
                       tensor_math_unary_op op, tensor_storage_ptr *out,
                       tensor_error *error);

enum tensor_math_binary_op {
    TENSOR_MATH_MINIMUM = 0,
    TENSOR_MATH_MAXIMUM,
    TENSOR_MATH_FMOD,
    TENSOR_MATH_REMAINDER
};

bool tensor_math_binary(const tensor_storage_ptr &a,
                        const tensor_storage_ptr &b,
                        tensor_math_binary_op op, tensor_storage_ptr *out,
                        tensor_error *error);

/* T4 generic layout operations.  pad/flip/roll/tile return dense new tensors;
 * stack returns a dense new tensor; unbind returns shared views. */
enum tensor_pad_mode {
    TENSOR_PAD_CONSTANT = 0,
    TENSOR_PAD_REFLECT,
    TENSOR_PAD_REPLICATE
};

bool tensor_pad(const tensor_storage_ptr &src,
                const std::vector<std::pair<std::size_t, std::size_t>> &pads,
                tensor_pad_mode mode, double value, tensor_storage_ptr *out,
                tensor_error *error);
bool tensor_flip(const tensor_storage_ptr &src,
                 const std::vector<std::size_t> &dims,
                 tensor_storage_ptr *out, tensor_error *error);
bool tensor_roll(const tensor_storage_ptr &src, std::int64_t shift,
                 std::size_t dim, tensor_storage_ptr *out,
                 tensor_error *error);
bool tensor_tile(const tensor_storage_ptr &src,
                 const std::vector<std::size_t> &reps,
                 tensor_storage_ptr *out, tensor_error *error);
bool tensor_stack(const std::vector<tensor_storage_ptr> &inputs,
                  std::size_t dim, tensor_storage_ptr *out,
                  tensor_error *error);
bool tensor_unbind(const tensor_storage_ptr &src, std::size_t dim,
                   std::vector<tensor_storage_ptr> *out, tensor_error *error);

/* T3 indexing, selection, search, and extra reductions. */
bool tensor_nonzero(const tensor_storage_ptr &src, tensor_storage_ptr *out,
                    tensor_error *error);
bool tensor_masked_select(const tensor_storage_ptr &src,
                          const tensor_storage_ptr &mask,
                          tensor_storage_ptr *out, tensor_error *error);
bool tensor_index_put(const tensor_storage_ptr &base,
                      const tensor_storage_ptr &indices,
                      const tensor_storage_ptr &values, bool add,
                      tensor_storage_ptr *out, tensor_error *error);
bool tensor_unique(const tensor_storage_ptr &src, tensor_storage_ptr *out,
                   tensor_error *error);
bool tensor_searchsorted(const tensor_storage_ptr &sorted,
                         const tensor_storage_ptr &values,
                         tensor_storage_ptr *out, tensor_error *error);

enum tensor_extra_reduce_op {
    TENSOR_EXTRA_ANY = 0,
    TENSOR_EXTRA_ALL,
    TENSOR_EXTRA_PROD,
    TENSOR_EXTRA_COUNT_NONZERO
};

bool tensor_reduce_extra(const tensor_storage_ptr &src,
                         tensor_extra_reduce_op op, int dim, bool keepdim,
                         tensor_number *scalar_out, tensor_storage_ptr *out,
                         tensor_error *error);

/* Fills a borrowed C ABI tensor view from a storage.  The view does not own
 * storage/buffer and remains valid only while the source storage lives. */
bool tensor_view_from_storage(const tensor_storage &storage,
                              ski_tensor_view *view, tensor_error *error);

/* Deterministic seeding for the per-thread tensor RNG. */
void tensor_rng_seed(std::uint64_t seed);
bool tensor_random(const std::vector<std::size_t> &shape, tensor_dtype dtype,
                   bool normal, tensor_storage_ptr *out, tensor_error *error);
bool tensor_randint(const std::vector<std::size_t> &shape, std::int64_t low,
                    std::int64_t high, tensor_dtype dtype,
                    tensor_storage_ptr *out, tensor_error *error);

/* Raw element comparison, independent of stride layout. */
bool tensor_equal(const tensor_storage &a, const tensor_storage &b);
/* Floating-point approximate equality; integer dtypes compare exactly. */
bool tensor_all_close(const tensor_storage &a, const tensor_storage &b,
                      double rtol, double atol);
std::string tensor_to_string(const tensor_storage &storage);

#endif
