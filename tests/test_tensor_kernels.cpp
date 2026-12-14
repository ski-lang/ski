#include "tensor_kernels.h"
#include "tensor_linalg.h"
#include "tensor_op.h"
#include "tensor_simd.h"

#include <algorithm>
#include <cmath>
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

} // namespace

int main() {
    const std::size_t sizes[] = {0, 1, 2, 3, 4, 5, 7, 8, 9, 17, 33};
    for (std::size_t count : sizes) {
        if (!check_binary_f32(count) || !check_binary_f64(count) ||
            !check_reductions(count))
            return 1;
    }
    if (!check_matmul_f64() || !check_unsigned_kernels() || !check_lu_det() || !check_lu_solve() ||
        !check_lu_inverse() || !check_lu_invalid() || !check_identity_diag() ||
        !check_tensor_op_registry())
        return 1;
    std::printf("tensor kernel tests passed\n");
    return 0;
}
