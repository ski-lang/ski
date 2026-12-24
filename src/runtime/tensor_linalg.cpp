#include "tensor_linalg.h"
#include "tensor_simd.h"

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstring>
#include <limits>
#include <utility>

namespace {

void fail(tensor_error *error, const char *kind, const std::string &message) {
    if (error)
        error->set(kind, message);
}

double pivot_epsilon(tensor_dtype dtype) {
    return dtype == TENSOR_F32 ? 1.1920929e-7 : 2.220446049250313e-16;
}

} // namespace

bool tensor_lu_factor(const tensor_storage_ptr &src, tensor_lu *out,
                      tensor_error *error) {
    if (!src) {
        fail(error, "tensor.shape", "cannot factor an empty tensor");
        return false;
    }
    if (src->rank() != 2 || src->shape[0] != src->shape[1]) {
        fail(error, "linalg.not_square", "LU requires a square matrix");
        return false;
    }
    if (src->dtype != TENSOR_F32 && src->dtype != TENSOR_F64) {
        fail(error, "tensor.unsupported_dtype",
             "linalg requires f32 or f64; use astype(\"f64\")");
        return false;
    }

    const std::size_t n = src->shape[0];
    out->dtype = src->dtype;
    out->n = n;
    out->data.assign(n * n, 0.0);
    out->pivots.resize(n);
    out->sign = 1.0;
    out->singular = false;

    double max_abs = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
        for (std::size_t j = 0; j < n; ++j) {
            const double value = tensor_read_double(*src, i * n + j);
            if (!std::isfinite(value)) {
                fail(error, "linalg.invalid_value",
                     "linalg input contains NaN or Inf");
                return false;
            }
            max_abs = std::max(max_abs, std::fabs(value));
            out->data[i * n + j] = value;
        }
    }
    if (n == 0)
        return true;

    const double scale = std::max(1.0, max_abs);
    const double tolerance =
        scale * (double)std::max<std::size_t>(n, 1) * pivot_epsilon(src->dtype) *
        16.0;

    for (std::size_t k = 0; k < n; ++k) {
        std::size_t pivot = k;
        double pivot_abs = std::fabs(out->data[k * n + k]);
        for (std::size_t i = k + 1; i < n; ++i) {
            const double candidate = std::fabs(out->data[i * n + k]);
            if (candidate > pivot_abs) {
                pivot = i;
                pivot_abs = candidate;
            }
        }
        out->pivots[k] = pivot;
        if (pivot != k) {
            for (std::size_t j = 0; j < n; ++j)
                std::swap(out->data[k * n + j], out->data[pivot * n + j]);
            out->sign = -out->sign;
        }

        const double pivot_value = out->data[k * n + k];
        if (std::fabs(pivot_value) <= tolerance) {
            out->singular = true;
            return true;
        }
        for (std::size_t i = k + 1; i < n; ++i) {
            const double factor = out->data[i * n + k] / pivot_value;
            out->data[i * n + k] = factor;
            for (std::size_t j = k + 1; j < n; ++j)
                out->data[i * n + j] -= factor * out->data[k * n + j];
        }
    }
    return true;
}

bool tensor_lu_det(const tensor_lu &factor, double *out, tensor_error *error) {
    if (!out) {
        fail(error, "tensor.shape", "missing determinant output");
        return false;
    }
    if (factor.singular) {
        *out = 0.0;
        return true;
    }
    double determinant = factor.sign;
    for (std::size_t i = 0; i < factor.n; ++i)
        determinant *= factor.data[i * factor.n + i];
    *out = determinant;
    return true;
}

bool tensor_lu_solve(const tensor_lu &factor, const tensor_storage_ptr &rhs,
                     tensor_storage_ptr *out, tensor_error *error) {
    if (!rhs) {
        fail(error, "tensor.shape", "cannot solve an empty right-hand side");
        return false;
    }
    if (rhs->dtype != factor.dtype) {
        fail(error, "tensor.dtype_mismatch",
             "solve operands must have the same dtype");
        return false;
    }

    std::size_t columns = 1;
    if (rhs->rank() == 1) {
        if (rhs->shape[0] != factor.n) {
            fail(error, "tensor.shape_mismatch",
                 "solve right-hand side length does not match");
            return false;
        }
    } else if (rhs->rank() == 2) {
        if (rhs->shape[0] != factor.n) {
            fail(error, "tensor.shape_mismatch",
                 "solve right-hand side row count does not match");
            return false;
        }
        columns = rhs->shape[1];
    } else {
        fail(error, "tensor.shape_mismatch",
             "solve right-hand side must be rank 1 or 2");
        return false;
    }
    if (factor.singular) {
        fail(error, "linalg.singular", "matrix is singular");
        return false;
    }

    const std::size_t n = factor.n;
    std::vector<double> values(n * columns, 0.0);
    for (std::size_t i = 0; i < n; ++i) {
        for (std::size_t j = 0; j < columns; ++j) {
            const double value =
                tensor_read_double(*rhs, i * columns + j);
            if (!std::isfinite(value)) {
                fail(error, "linalg.invalid_value",
                     "solve right-hand side contains NaN or Inf");
                return false;
            }
            values[i * columns + j] = value;
        }
    }

    /* Apply the recorded row exchanges, then solve L*y = P*b and U*x = y. */
    for (std::size_t k = 0; k < n; ++k) {
        const std::size_t pivot = factor.pivots[k];
        if (pivot == k)
            continue;
        for (std::size_t j = 0; j < columns; ++j)
            std::swap(values[k * columns + j],
                      values[pivot * columns + j]);
    }
    for (std::size_t i = 0; i < n; ++i) {
        for (std::size_t j = 0; j < i; ++j) {
            const double factor_value = factor.data[i * n + j];
            for (std::size_t c = 0; c < columns; ++c)
                values[i * columns + c] -=
                    factor_value * values[j * columns + c];
        }
    }
    for (std::size_t i = n; i-- > 0;) {
        for (std::size_t j = i + 1; j < n; ++j) {
            const double factor_value = factor.data[i * n + j];
            for (std::size_t c = 0; c < columns; ++c)
                values[i * columns + c] -=
                    factor_value * values[j * columns + c];
        }
        const double pivot = factor.data[i * n + i];
        for (std::size_t c = 0; c < columns; ++c)
            values[i * columns + c] /= pivot;
    }

    tensor_storage_ptr result =
        tensor_new_storage(factor.dtype, rhs->shape, error);
    if (!result)
        return false;
    for (std::size_t i = 0; i < n; ++i) {
        for (std::size_t j = 0; j < columns; ++j) {
            if (!tensor_write_double(*result, i * columns + j,
                                     values[i * columns + j], error))
                return false;
        }
    }
    *out = std::move(result);
    return true;
}

bool tensor_lu_inverse(const tensor_lu &factor, tensor_storage_ptr *out,
                       tensor_error *error) {
    if (factor.singular) {
        fail(error, "linalg.singular", "matrix is singular");
        return false;
    }
    tensor_storage_ptr identity =
        tensor_new_storage(factor.dtype, {factor.n, factor.n}, error);
    if (!identity)
        return false;
    for (std::size_t i = 0; i < factor.n; ++i) {
        if (!tensor_write_double(*identity, i * factor.n + i, 1.0, error))
            return false;
    }
    return tensor_lu_solve(factor, identity, out, error);
}

bool tensor_identity(tensor_dtype dtype, std::size_t n,
                     tensor_storage_ptr *out, tensor_error *error) {
    tensor_storage_ptr result =
        tensor_new_storage(dtype, {n, n}, error);
    if (!result)
        return false;
    for (std::size_t i = 0; i < n; ++i) {
        if (!tensor_write_double(*result, i * n + i, 1.0, error))
            return false;
    }
    *out = std::move(result);
    return true;
}

bool tensor_diag(const tensor_storage_ptr &vector, tensor_storage_ptr *out,
                 tensor_error *error) {
    if (!vector) {
        fail(error, "tensor.shape", "cannot build diag from an empty tensor");
        return false;
    }
    if (vector->rank() != 1) {
        fail(error, "tensor.rank", "diag requires a rank-1 vector");
        return false;
    }
    const std::size_t n = vector->count();
    tensor_storage_ptr result =
        tensor_new_storage(vector->dtype, {n, n}, error);
    if (!result)
        return false;

    const bool integer =
        vector->dtype == TENSOR_I8 || vector->dtype == TENSOR_I16 ||
        vector->dtype == TENSOR_I32 || vector->dtype == TENSOR_I64;
    for (std::size_t i = 0; i < n; ++i) {
        if (integer) {
            std::size_t offset = 0;
            if (!vector->flat_byte_offset(i, &offset)) {
                fail(error, "tensor.index", "invalid vector index");
                return false;
            }
            std::int64_t value = 0;
            if (vector->dtype == TENSOR_I8) {
                std::int8_t narrow = 0;
                std::memcpy(&narrow, vector->host_bytes() + offset, sizeof(narrow));
                value = narrow;
            } else if (vector->dtype == TENSOR_I16) {
                std::int16_t narrow = 0;
                std::memcpy(&narrow, vector->host_bytes() + offset, sizeof(narrow));
                value = narrow;
            } else if (vector->dtype == TENSOR_I32) {
                std::int32_t narrow = 0;
                std::memcpy(&narrow, vector->host_bytes() + offset, sizeof(narrow));
                value = narrow;
            } else {
                std::memcpy(&value, vector->host_bytes() + offset, sizeof(value));
            }
            if (!tensor_write_int64(*result, i * n + i, value, error))
                return false;
        } else if (!tensor_write_double(
                       *result, i * n + i, tensor_read_double(*vector, i),
                       error)) {
            return false;
        }
    }
    *out = std::move(result);
    return true;
}

namespace {

void fail_linalg(tensor_error *error, const char *kind,
                 const std::string &message) {
    if (error)
        error->set(kind, message);
}

double linalg_epsilon(tensor_dtype dtype) {
    return dtype == TENSOR_F32 ? 1.1920929e-7 : 2.220446049250313e-16;
}

bool require_real_matrix(const tensor_storage_ptr &src, const char *op,
                         tensor_error *error) {
    if (!src) {
        fail_linalg(error, "tensor.shape",
                    std::string(op) + " requires a non-empty tensor");
        return false;
    }
    if (src->rank() != 2) {
        fail_linalg(error, "tensor.rank",
                    std::string(op) + " requires a rank-2 matrix");
        return false;
    }
    if (src->dtype != TENSOR_F32 && src->dtype != TENSOR_F64) {
        fail_linalg(error, "tensor.unsupported_dtype",
                    std::string(op) +
                        " requires f32 or f64; use astype(\"f64\")");
        return false;
    }
    return true;
}

bool read_matrix_row_major(const tensor_storage_ptr &src,
                           std::vector<double> *out, double *max_abs,
                           tensor_error *error) {
    const std::size_t rows = src->shape[0];
    const std::size_t cols = src->shape[1];
    out->assign(rows * cols, 0.0);
    double scale = 0.0;
    for (std::size_t i = 0; i < rows; ++i) {
        for (std::size_t j = 0; j < cols; ++j) {
            const double value = tensor_read_double(*src, i * cols + j);
            if (!std::isfinite(value)) {
                fail_linalg(error, "linalg.invalid_value",
                            "linalg input contains NaN or Inf");
                return false;
            }
            (*out)[i * cols + j] = value;
            scale = std::max(scale, std::fabs(value));
        }
    }
    if (max_abs)
        *max_abs = scale;
    return true;
}

bool store_matrix(tensor_storage_ptr *out, tensor_dtype dtype,
                  const std::vector<std::size_t> &shape,
                  const std::vector<double> &values, tensor_error *error) {
    tensor_storage_ptr storage = tensor_new_storage(dtype, shape, error);
    if (!storage)
        return false;
    for (std::size_t i = 0; i < values.size(); ++i) {
        if (!tensor_write_double(*storage, i, values[i], error))
            return false;
    }
    *out = std::move(storage);
    return true;
}

/* One-sided Jacobi SVD for m >= n.  Input/output matrices are row-major. */
bool jacobi_svd_core(const std::vector<double> &input, std::size_t m,
                     std::size_t n, double tolerance,
                     std::vector<double> *u_out, std::vector<double> *s_out,
                     std::vector<double> *vt_out, tensor_error *error) {
    if (m < n) {
        fail_linalg(error, "linalg.svd", "internal SVD shape mismatch");
        return false;
    }
    std::vector<double> a(m * n, 0.0);
    for (std::size_t i = 0; i < m; ++i) {
        for (std::size_t j = 0; j < n; ++j)
            a[j * m + i] = input[i * n + j];
    }
    std::vector<double> v(n * n, 0.0);
    for (std::size_t i = 0; i < n; ++i)
        v[i * n + i] = 1.0;

    const std::size_t max_sweeps = 60;
    for (std::size_t sweep = 0; sweep < max_sweeps; ++sweep) {
        std::size_t rotations = 0;
        for (std::size_t p = 0; p + 1 < n; ++p) {
            for (std::size_t q = p + 1; q < n; ++q) {
                double alpha = 0.0;
                double beta = 0.0;
                double gamma = 0.0;
                tensor_simd_jacobi_dots_f64(
                    a.data() + p * m, a.data() + q * m, m, &alpha, &beta,
                    &gamma);
                if (alpha == 0.0 || beta == 0.0)
                    continue;
                if (std::fabs(gamma) <=
                    tolerance * std::sqrt(alpha) * std::sqrt(beta))
                    continue;

                const double zeta = (beta - alpha) / (2.0 * gamma);
                const double t =
                    (zeta >= 0.0 ? 1.0 : -1.0) /
                    (std::fabs(zeta) + std::sqrt(1.0 + zeta * zeta));
                const double c = 1.0 / std::sqrt(1.0 + t * t);
                const double s = c * t;
                tensor_simd_jacobi_rotate_f64(a.data() + p * m,
                                              a.data() + q * m, m, c, s);
                tensor_simd_jacobi_rotate_f64(v.data() + p * n,
                                              v.data() + q * n, n, c, s);
                ++rotations;
            }
        }
        if (rotations == 0)
            break;
    }

    std::vector<double> sigma(n, 0.0);
    for (std::size_t j = 0; j < n; ++j) {
        double norm2 = 0.0;
        for (std::size_t i = 0; i < m; ++i)
            norm2 += a[j * m + i] * a[j * m + i];
        sigma[j] = std::sqrt(norm2);
    }
    std::vector<std::size_t> order(n);
    for (std::size_t j = 0; j < n; ++j)
        order[j] = j;
    std::stable_sort(order.begin(), order.end(),
                     [&sigma](std::size_t left, std::size_t right) {
                         if (sigma[left] != sigma[right])
                             return sigma[left] > sigma[right];
                         return left < right;
                     });

    const std::size_t k = n;
    std::vector<double> u(m * k, 0.0);
    std::vector<double> vt(k * n, 0.0);
    s_out->assign(k, 0.0);
    const double max_sigma = sigma[order[0]];
    const double zero_tolerance = max_sigma * 1e-12;
    for (std::size_t j = 0; j < k; ++j) {
        const std::size_t column = order[j];
        const double singular = sigma[column];
        (*s_out)[j] = singular;
        for (std::size_t c = 0; c < n; ++c)
            vt[j * n + c] = v[column * n + c];
        if (singular > zero_tolerance) {
            for (std::size_t i = 0; i < m; ++i)
                u[j * m + i] = a[column * m + i] / singular;
            continue;
        }
        /* Complete a zero singular vector with an orthonormal basis vector so
         * U stays orthonormal for rank-deficient input. */
        bool filled = false;
        for (std::size_t candidate = 0; candidate < m && !filled; ++candidate) {
            std::vector<double> basis(m, 0.0);
            basis[candidate] = 1.0;
            for (std::size_t previous = 0; previous < j; ++previous) {
                double dot = 0.0;
                for (std::size_t i = 0; i < m; ++i)
                    dot += u[previous * m + i] * basis[i];
                for (std::size_t i = 0; i < m; ++i)
                    basis[i] -= dot * u[previous * m + i];
            }
            for (std::size_t previous = 0; previous < j; ++previous) {
                double dot = 0.0;
                for (std::size_t i = 0; i < m; ++i)
                    dot += u[previous * m + i] * basis[i];
                for (std::size_t i = 0; i < m; ++i)
                    basis[i] -= dot * u[previous * m + i];
            }
            double norm2 = 0.0;
            for (double value : basis)
                norm2 += value * value;
            if (norm2 <= 1e-20)
                continue;
            const double inverse = 1.0 / std::sqrt(norm2);
            for (std::size_t i = 0; i < m; ++i)
                u[j * m + i] = basis[i] * inverse;
            filled = true;
        }
    }
    std::vector<double> u_row(m * k, 0.0);
    for (std::size_t i = 0; i < m; ++i)
        for (std::size_t j = 0; j < k; ++j)
            u_row[i * k + j] = u[j * m + i];
    *u_out = std::move(u_row);
    *vt_out = std::move(vt);
    return true;
}

bool svd_any(const std::vector<double> &a, std::size_t m, std::size_t n,
             double tolerance, std::vector<double> *u,
             std::vector<double> *s, std::vector<double> *vt,
             tensor_error *error) {
    if (m >= n)
        return jacobi_svd_core(a, m, n, tolerance, u, s, vt, error);

    std::vector<double> transposed(n * m, 0.0);
    for (std::size_t i = 0; i < n; ++i)
        for (std::size_t j = 0; j < m; ++j)
            transposed[i * m + j] = a[j * n + i];

    std::vector<double> transposed_u;
    std::vector<double> transposed_s;
    std::vector<double> transposed_vt;
    if (!jacobi_svd_core(transposed, n, m, tolerance, &transposed_u,
                         &transposed_s, &transposed_vt, error))
        return false;

    const std::size_t k = m;
    std::vector<double> result_u(m * k, 0.0);
    std::vector<double> result_vt(k * n, 0.0);
    for (std::size_t i = 0; i < m; ++i)
        for (std::size_t j = 0; j < k; ++j)
            result_u[i * k + j] = transposed_vt[j * m + i];
    for (std::size_t j = 0; j < k; ++j)
        for (std::size_t i = 0; i < n; ++i)
            result_vt[j * n + i] = transposed_u[i * k + j];
    *u = std::move(result_u);
    *s = std::move(transposed_s);
    *vt = std::move(result_vt);
    return true;
}

} // namespace

bool tensor_qr(const tensor_storage_ptr &src, tensor_storage_ptr *q,
               tensor_storage_ptr *r, tensor_error *error) {
    if (!require_real_matrix(src, "qr", error))
        return false;
    const std::size_t m = src->shape[0];
    const std::size_t n = src->shape[1];
    const std::size_t k = std::min(m, n);

    std::vector<double> a;
    double max_abs = 0.0;
    if (!read_matrix_row_major(src, &a, &max_abs, error))
        return false;

    const double scale = max_abs == 0.0 ? 1.0 : max_abs;
    const double tolerance =
        scale * static_cast<double>(std::max(m, n)) *
        linalg_epsilon(src->dtype) * 16.0;

    std::vector<double> house(m * k, 0.0);
    std::vector<double> tau(k, 0.0);
    for (std::size_t j = 0; j < k; ++j) {
        double norm2 = 0.0;
        for (std::size_t i = j; i < m; ++i)
            norm2 += a[i * n + j] * a[i * n + j];
        if (norm2 <= tolerance * tolerance)
            continue;
        const double norm = std::sqrt(norm2);
        const double alpha = a[j * n + j] >= 0.0 ? -norm : norm;
        for (std::size_t i = j; i < m; ++i)
            house[i * k + j] = a[i * n + j];
        house[j * k + j] -= alpha;
        double vnorm2 = 0.0;
        for (std::size_t i = j; i < m; ++i)
            vnorm2 += house[i * k + j] * house[i * k + j];
        if (vnorm2 <= tolerance * tolerance)
            continue;
        tau[j] = 2.0 / vnorm2;
        for (std::size_t c = j; c < n; ++c) {
            double dot = 0.0;
            for (std::size_t i = j; i < m; ++i)
                dot += house[i * k + j] * a[i * n + c];
            const double factor = tau[j] * dot;
            for (std::size_t i = j; i < m; ++i)
                a[i * n + c] -= factor * house[i * k + j];
        }
    }

    std::vector<double> r_values(k * n, 0.0);
    for (std::size_t i = 0; i < k; ++i)
        for (std::size_t j = i; j < n; ++j)
            r_values[i * n + j] = a[i * n + j];

    std::vector<double> q_values(m * k, 0.0);
    for (std::size_t i = 0; i < k; ++i)
        q_values[i * k + i] = 1.0;
    for (std::size_t step = k; step-- > 0;) {
        if (tau[step] == 0.0)
            continue;
        for (std::size_t c = 0; c < k; ++c) {
            double dot = 0.0;
            for (std::size_t i = step; i < m; ++i)
                dot += house[i * k + step] * q_values[i * k + c];
            const double factor = tau[step] * dot;
            for (std::size_t i = step; i < m; ++i)
                q_values[i * k + c] -= factor * house[i * k + step];
        }
    }

    if (!store_matrix(q, src->dtype, {m, k}, q_values, error))
        return false;
    if (!store_matrix(r, src->dtype, {k, n}, r_values, error))
        return false;
    return true;
}

bool tensor_cholesky(const tensor_storage_ptr &src, tensor_storage_ptr *out,
                     tensor_error *error) {
    if (!require_real_matrix(src, "cholesky", error))
        return false;
    const std::size_t n = src->shape[0];
    if (src->shape[0] != src->shape[1]) {
        fail_linalg(error, "linalg.not_square",
                    "cholesky requires a square matrix");
        return false;
    }

    std::vector<double> a;
    double max_abs = 0.0;
    if (!read_matrix_row_major(src, &a, &max_abs, error))
        return false;
    const double tolerance =
        max_abs * static_cast<double>(std::max<std::size_t>(n, 1)) *
        linalg_epsilon(src->dtype) * 16.0;

    std::vector<double> lower(n * n, 0.0);
    for (std::size_t i = 0; i < n; ++i) {
        for (std::size_t j = 0; j <= i; ++j) {
            double sum = a[i * n + j];
            for (std::size_t c = 0; c < j; ++c)
                sum -= lower[i * n + c] * lower[j * n + c];
            if (i == j) {
                if (sum <= tolerance) {
                    fail_linalg(
                        error, "linalg.not_positive_definite",
                        "cholesky requires a positive-definite matrix");
                    return false;
                }
                lower[i * n + j] = std::sqrt(sum);
            } else {
                if (lower[j * n + j] <= tolerance) {
                    fail_linalg(
                        error, "linalg.not_positive_definite",
                        "cholesky requires a positive-definite matrix");
                    return false;
                }
                lower[i * n + j] = sum / lower[j * n + j];
            }
        }
    }
    return store_matrix(out, src->dtype, {n, n}, lower, error);
}

bool tensor_svd(const tensor_storage_ptr &src, tensor_storage_ptr *u,
                tensor_storage_ptr *s, tensor_storage_ptr *vt,
                tensor_error *error) {
    if (!require_real_matrix(src, "svd", error))
        return false;
    const std::size_t m = src->shape[0];
    const std::size_t n = src->shape[1];
    const std::size_t k = std::min(m, n);

    std::vector<double> a;
    double max_abs = 0.0;
    if (!read_matrix_row_major(src, &a, &max_abs, error))
        return false;
    if (k == 0) {
        if (!store_matrix(u, src->dtype, {m, 0}, {}, error))
            return false;
        if (!store_matrix(s, src->dtype, {0}, {}, error))
            return false;
        return store_matrix(vt, src->dtype, {0, n}, {}, error);
    }
    const double tolerance =
        linalg_epsilon(src->dtype) * 8.0;
    std::vector<double> u_values;
    std::vector<double> s_values;
    std::vector<double> vt_values;
    if (!svd_any(a, m, n, tolerance, &u_values, &s_values, &vt_values, error))
        return false;
    if (!store_matrix(u, src->dtype, {m, k}, u_values, error))
        return false;
    if (!store_matrix(s, src->dtype, {k}, s_values, error))
        return false;
    return store_matrix(vt, src->dtype, {k, n}, vt_values, error);
}

bool tensor_lstsq(const tensor_storage_ptr &a, const tensor_storage_ptr &b,
                  tensor_storage_ptr *out, tensor_error *error) {
    if (!require_real_matrix(a, "lstsq", error))
        return false;
    if (!b) {
        fail_linalg(error, "tensor.shape",
                    "lstsq requires a non-empty right-hand side");
        return false;
    }
    if (b->rank() != 1) {
        fail_linalg(error, "tensor.rank",
                    "lstsq requires a rank-1 right-hand side");
        return false;
    }
    if (tensor_dtype_is_complex(b->dtype)) {
        fail_linalg(error, "tensor.unsupported_dtype",
                    "lstsq requires a real right-hand side");
        return false;
    }
    const std::size_t m = a->shape[0];
    const std::size_t n = a->shape[1];
    if (m < n) {
        fail_linalg(error, "linalg.shape_mismatch",
                    "lstsq requires rows >= columns");
        return false;
    }
    if (b->count() != m) {
        fail_linalg(error, "tensor.shape_mismatch",
                    "lstsq RHS length does not match");
        return false;
    }

    std::vector<double> matrix;
    double max_abs = 0.0;
    if (!read_matrix_row_major(a, &matrix, &max_abs, error))
        return false;
    if (n == 0)
        return store_matrix(out, a->dtype, {0}, {}, error);

    std::vector<double> rhs(m, 0.0);
    for (std::size_t i = 0; i < m; ++i)
        rhs[i] = tensor_read_double(*b, i);

    std::vector<double> u_values;
    std::vector<double> s_values;
    std::vector<double> vt_values;
    if (!svd_any(matrix, m, n, linalg_epsilon(a->dtype) * 8.0, &u_values,
                 &s_values, &vt_values, error))
        return false;

    const double largest = s_values.empty() ? 0.0 : s_values[0];
    const double tolerance =
        linalg_epsilon(a->dtype) * static_cast<double>(std::max(m, n)) * largest;
    std::vector<double> solution(n, 0.0);
    for (std::size_t i = 0; i < n; ++i) {
        if (s_values[i] <= tolerance || s_values[i] == 0.0)
            continue;
        double projection = 0.0;
        for (std::size_t row = 0; row < m; ++row)
            projection += u_values[row * n + i] * rhs[row];
        projection /= s_values[i];
        for (std::size_t col = 0; col < n; ++col)
            solution[col] += projection * vt_values[i * n + col];
    }
    return store_matrix(out, a->dtype, {n}, solution, error);
}

namespace {

using complex_value = std::complex<double>;

bool read_complex_parts(const tensor_storage_ptr &real,
                        const tensor_storage_ptr &imag, const char *op,
                        std::size_t *rows, std::size_t *cols,
                        std::vector<complex_value> *values, double *max_abs,
                        tensor_error *error) {
    if (!real || !imag) {
        fail_linalg(error, "tensor.shape",
                    std::string(op) + " requires non-empty tensors");
        return false;
    }
    if (real->rank() != 2 || imag->rank() != 2) {
        fail_linalg(error, "tensor.rank",
                    std::string(op) +
                        " requires rank-2 real and imaginary tensors");
        return false;
    }
    if (real->shape != imag->shape) {
        fail_linalg(error, "tensor.shape_mismatch",
                    "complex real and imaginary shapes must match");
        return false;
    }
    if (real->dtype != imag->dtype) {
        fail_linalg(error, "tensor.dtype_mismatch",
                    "complex real and imaginary dtypes must match");
        return false;
    }
    if (real->dtype != TENSOR_F32 && real->dtype != TENSOR_F64) {
        fail_linalg(error, "tensor.unsupported_dtype",
                    std::string(op) +
                        " requires f32 or f64 real/imag parts");
        return false;
    }
    const std::size_t row_count = real->shape[0];
    const std::size_t col_count = real->shape[1];
    values->assign(row_count * col_count, complex_value(0.0, 0.0));
    double scale = 0.0;
    for (std::size_t i = 0; i < row_count; ++i) {
        for (std::size_t j = 0; j < col_count; ++j) {
            const double re =
                tensor_read_double(*real, i * col_count + j);
            const double im =
                tensor_read_double(*imag, i * col_count + j);
            if (!std::isfinite(re) || !std::isfinite(im)) {
                fail_linalg(error, "linalg.invalid_value",
                            "linalg input contains NaN or Inf");
                return false;
            }
            (*values)[i * col_count + j] = complex_value(re, im);
            scale = std::max(scale, std::fabs(re));
            scale = std::max(scale, std::fabs(im));
        }
    }
    *rows = row_count;
    *cols = col_count;
    if (max_abs)
        *max_abs = scale;
    return true;
}

bool store_complex_parts(const std::vector<complex_value> &values,
                         tensor_dtype dtype,
                         const std::vector<std::size_t> &shape,
                         tensor_storage_ptr *real_out,
                         tensor_storage_ptr *imag_out,
                         tensor_error *error) {
    std::vector<double> real(values.size(), 0.0);
    std::vector<double> imag(values.size(), 0.0);
    for (std::size_t i = 0; i < values.size(); ++i) {
        real[i] = values[i].real();
        imag[i] = values[i].imag();
    }
    if (!store_matrix(real_out, dtype, shape, real, error))
        return false;
    return store_matrix(imag_out, dtype, shape, imag, error);
}

bool read_real_square_matrix(const tensor_storage_ptr &src, const char *op,
                             std::size_t *n, std::vector<double> *values,
                             double *max_abs, tensor_error *error) {
    if (!require_real_matrix(src, op, error))
        return false;
    if (src->shape[0] != src->shape[1]) {
        fail_linalg(error, "linalg.not_square",
                    std::string(op) + " requires a square matrix");
        return false;
    }
    if (!read_matrix_row_major(src, values, max_abs, error))
        return false;
    *n = src->shape[0];
    return true;
}

bool complex_solve_linear(std::vector<complex_value> a, std::size_t n,
                          const std::vector<complex_value> &b, std::size_t nrhs,
                          double max_abs_a, tensor_dtype dtype,
                          std::vector<complex_value> *solution,
                          const char *singular_message,
                          tensor_error *error) {
    solution->assign(n * nrhs, complex_value(0.0, 0.0));
    if (n == 0)
        return true;
    const double scale = std::max(1.0, max_abs_a);
    const double tolerance =
        scale * static_cast<double>(std::max<std::size_t>(n, 1)) *
        linalg_epsilon(dtype) * 16.0;
    std::vector<complex_value> rhs = b;
    for (std::size_t k = 0; k < n; ++k) {
        std::size_t pivot_row = k;
        double pivot_abs = std::abs(a[k * n + k]);
        for (std::size_t i = k + 1; i < n; ++i) {
            const double candidate = std::abs(a[i * n + k]);
            if (candidate > pivot_abs) {
                pivot_row = i;
                pivot_abs = candidate;
            }
        }
        if (pivot_abs <= tolerance) {
            fail_linalg(error, "linalg.singular", singular_message);
            return false;
        }
        if (pivot_row != k) {
            for (std::size_t j = 0; j < n; ++j)
                std::swap(a[k * n + j], a[pivot_row * n + j]);
            for (std::size_t j = 0; j < nrhs; ++j)
                std::swap(rhs[k * nrhs + j], rhs[pivot_row * nrhs + j]);
        }
        const complex_value pivot = a[k * n + k];
        for (std::size_t i = k + 1; i < n; ++i) {
            const complex_value factor = a[i * n + k] / pivot;
            a[i * n + k] = factor;
            for (std::size_t j = k + 1; j < n; ++j)
                a[i * n + j] -= factor * a[k * n + j];
            for (std::size_t j = 0; j < nrhs; ++j)
                rhs[i * nrhs + j] -= factor * rhs[k * nrhs + j];
        }
    }
    for (std::size_t i = n; i-- > 0;) {
        for (std::size_t j = 0; j < nrhs; ++j) {
            complex_value value = rhs[i * nrhs + j];
            for (std::size_t k = i + 1; k < n; ++k)
                value -= a[i * n + k] * (*solution)[k * nrhs + j];
            (*solution)[i * nrhs + j] = value / a[i * n + i];
        }
    }
    return true;
}

bool complex_determinant(std::vector<complex_value> a, std::size_t n,
                         double max_abs_a, tensor_dtype dtype,
                         complex_value *determinant, tensor_error *error) {
    (void)error;
    if (n == 0) {
        *determinant = complex_value(1.0, 0.0);
        return true;
    }
    const double scale = std::max(1.0, max_abs_a);
    const double tolerance =
        scale * static_cast<double>(std::max<std::size_t>(n, 1)) *
        linalg_epsilon(dtype) * 16.0;
    complex_value result(1.0, 0.0);
    for (std::size_t k = 0; k < n; ++k) {
        std::size_t pivot_row = k;
        double pivot_abs = std::abs(a[k * n + k]);
        for (std::size_t i = k + 1; i < n; ++i) {
            const double candidate = std::abs(a[i * n + k]);
            if (candidate > pivot_abs) {
                pivot_row = i;
                pivot_abs = candidate;
            }
        }
        if (pivot_abs <= tolerance) {
            *determinant = complex_value(0.0, 0.0);
            return true;
        }
        if (pivot_row != k) {
            for (std::size_t j = 0; j < n; ++j)
                std::swap(a[k * n + j], a[pivot_row * n + j]);
            result = -result;
        }
        const complex_value pivot = a[k * n + k];
        result *= pivot;
        for (std::size_t i = k + 1; i < n; ++i) {
            const complex_value factor = a[i * n + k] / pivot;
            a[i * n + k] = factor;
            for (std::size_t j = k + 1; j < n; ++j)
                a[i * n + j] -= factor * a[k * n + j];
        }
    }
    *determinant = result;
    return true;
}

void left_apply_givens(std::vector<complex_value> &a, std::size_t n,
                       std::size_t index, double c,
                       const complex_value &s) {
    for (std::size_t col = 0; col < n; ++col) {
        const complex_value x = a[index * n + col];
        const complex_value y = a[(index + 1) * n + col];
        a[index * n + col] = c * x + s * y;
        a[(index + 1) * n + col] = -std::conj(s) * x + c * y;
    }
}

void right_apply_givens_adjoint(std::vector<complex_value> &a,
                                std::size_t rows, std::size_t cols,
                                std::size_t index, double c,
                                const complex_value &s) {
    for (std::size_t row = 0; row < rows; ++row) {
        const complex_value x = a[row * cols + index];
        const complex_value y = a[row * cols + index + 1];
        a[row * cols + index] = c * x + std::conj(s) * y;
        a[row * cols + index + 1] = -s * x + c * y;
    }
}

void make_givens(const complex_value &a, const complex_value &b, double *c,
                 complex_value *s) {
    const double abs_a = std::abs(a);
    const double abs_b = std::abs(b);
    const double radius = std::hypot(abs_a, abs_b);
    if (radius == 0.0) {
        *c = 1.0;
        *s = complex_value(0.0, 0.0);
        return;
    }
    if (abs_a == 0.0) {
        *c = 0.0;
        *s = complex_value(1.0, 0.0);
        return;
    }
    *c = abs_a / radius;
    const complex_value phase = a / abs_a;
    *s = phase * std::conj(b) / radius;
}

void complex_hessenberg(std::vector<complex_value> &a, std::size_t n,
                        std::vector<complex_value> *q, bool accumulate_q) {
    if (n < 3)
        return;
    for (std::size_t k = 0; k + 2 < n; ++k) {
        const std::size_t start = k + 1;
        const std::size_t length = n - start;
        std::vector<complex_value> v(length);
        double norm2 = 0.0;
        for (std::size_t i = 0; i < length; ++i) {
            v[i] = a[(start + i) * n + k];
            norm2 += std::norm(v[i]);
        }
        const double norm = std::sqrt(norm2);
        if (norm == 0.0)
            continue;
        const double x0_abs = std::abs(v[0]);
        const complex_value phase =
            x0_abs == 0.0 ? complex_value(1.0, 0.0) : v[0] / x0_abs;
        const complex_value alpha = -phase * norm;
        v[0] -= alpha;
        double vnorm2 = 0.0;
        for (const complex_value &value : v)
            vnorm2 += std::norm(value);
        if (vnorm2 == 0.0)
            continue;
        const double beta = 2.0 / vnorm2;

        for (std::size_t col = 0; col < n; ++col) {
            complex_value dot(0.0, 0.0);
            for (std::size_t i = 0; i < length; ++i)
                dot += std::conj(v[i]) * a[(start + i) * n + col];
            const complex_value factor = beta * dot;
            for (std::size_t i = 0; i < length; ++i)
                a[(start + i) * n + col] -= factor * v[i];
        }
        for (std::size_t row = 0; row < n; ++row) {
            complex_value dot(0.0, 0.0);
            for (std::size_t i = 0; i < length; ++i)
                dot += a[row * n + start + i] * v[i];
            const complex_value factor = beta * dot;
            for (std::size_t i = 0; i < length; ++i)
                a[row * n + start + i] -= factor * std::conj(v[i]);
        }
        for (std::size_t i = start + 1; i < n; ++i)
            a[i * n + k] = complex_value(0.0, 0.0);
        if (accumulate_q) {
            for (std::size_t row = 0; row < n; ++row) {
                complex_value dot(0.0, 0.0);
                for (std::size_t i = 0; i < length; ++i)
                    dot += (*q)[row * n + start + i] * v[i];
                const complex_value factor = beta * dot;
                for (std::size_t i = 0; i < length; ++i)
                    (*q)[row * n + start + i] -= factor * std::conj(v[i]);
            }
        }
    }
}

bool complex_qr_schur(std::vector<complex_value> &a, std::size_t n,
                      std::vector<complex_value> *q, bool accumulate_q,
                      const char *op, tensor_error *error) {
    complex_hessenberg(a, n, q, accumulate_q);
    if (n == 0)
        return true;
    double scale = 0.0;
    for (const complex_value &value : a)
        scale = std::max(scale, std::abs(value));
    if (scale == 0.0)
        return true;
    const double epsilon = std::numeric_limits<double>::epsilon();
    const double tolerance = epsilon * 32.0 * scale;
    std::size_t active = n;
    std::size_t iterations = 0;
    const std::size_t max_iterations = 200 * n + 200;
    std::vector<double> cs(n, 1.0);
    std::vector<complex_value> sn(n, complex_value(0.0, 0.0));
    while (active > 0) {
        std::size_t start = active - 1;
        while (start > 0) {
            if (std::abs(a[start * n + start - 1]) <= tolerance) {
                a[start * n + start - 1] = complex_value(0.0, 0.0);
                break;
            }
            --start;
        }
        if (start == active - 1) {
            --active;
            continue;
        }
        const std::size_t last = active - 1;
        const complex_value aa = a[(last - 1) * n + last - 1];
        const complex_value bb = a[(last - 1) * n + last];
        const complex_value cc = a[last * n + last - 1];
        const complex_value dd = a[last * n + last];
        const complex_value trace = 0.5 * (aa + dd);
        const complex_value diff = 0.5 * (aa - dd);
        const complex_value disc =
            std::sqrt(diff * diff + bb * cc);
        const complex_value lambda1 = trace + disc;
        const complex_value lambda2 = trace - disc;
        const complex_value shift =
            std::abs(lambda1 - dd) <= std::abs(lambda2 - dd) ? lambda1
                                                             : lambda2;

        for (std::size_t i = start; i < active; ++i)
            a[i * n + i] -= shift;
        for (std::size_t j = start; j + 1 < active; ++j) {
            make_givens(a[j * n + j], a[(j + 1) * n + j], &cs[j], &sn[j]);
            left_apply_givens(a, n, j, cs[j], sn[j]);
            a[(j + 1) * n + j] = complex_value(0.0, 0.0);
        }
        for (std::size_t j = start; j + 1 < active; ++j)
            right_apply_givens_adjoint(a, n, n, j, cs[j], sn[j]);
        for (std::size_t i = start; i < active; ++i)
            a[i * n + i] += shift;
        if (accumulate_q) {
            for (std::size_t j = start; j + 1 < active; ++j)
                right_apply_givens_adjoint(*q, n, n, j, cs[j], sn[j]);
        }
        ++iterations;
        if (iterations > max_iterations) {
            fail_linalg(error, "linalg.convergence",
                        std::string(op) + " did not converge");
            return false;
        }
    }
    for (std::size_t i = 1; i < n; ++i)
        for (std::size_t j = 0; j < i; ++j)
            a[i * n + j] = complex_value(0.0, 0.0);
    return true;
}

void normalize_complex_vector(std::vector<complex_value> &vector) {
    double norm2 = 0.0;
    for (const complex_value &value : vector)
        norm2 += std::norm(value);
    if (norm2 <= 0.0)
        return;
    const double inverse = 1.0 / std::sqrt(norm2);
    for (complex_value &value : vector)
        value *= inverse;
}

void complex_nullspace_basis(const std::vector<complex_value> &matrix,
                             std::size_t n,
                             std::vector<std::vector<complex_value>> *basis) {
    std::vector<complex_value> reduced = matrix;
    double scale = 0.0;
    for (const complex_value &value : reduced)
        scale = std::max(scale, std::abs(value));
    const double tolerance = 1e-11 * std::max(1.0, scale);
    std::vector<std::size_t> pivots;
    std::size_t row = 0;
    for (std::size_t col = 0; col < n && row < n; ++col) {
        std::size_t pivot_row = row;
        double best = std::abs(reduced[row * n + col]);
        for (std::size_t i = row + 1; i < n; ++i) {
            const double candidate = std::abs(reduced[i * n + col]);
            if (candidate > best) {
                best = candidate;
                pivot_row = i;
            }
        }
        if (best <= tolerance)
            continue;
        if (pivot_row != row) {
            for (std::size_t j = 0; j < n; ++j)
                std::swap(reduced[row * n + j],
                          reduced[pivot_row * n + j]);
        }
        const complex_value inverse = 1.0 / reduced[row * n + col];
        for (std::size_t j = 0; j < n; ++j)
            reduced[row * n + j] *= inverse;
        for (std::size_t i = 0; i < n; ++i) {
            if (i == row)
                continue;
            const complex_value factor = reduced[i * n + col];
            if (std::abs(factor) == 0.0)
                continue;
            for (std::size_t j = 0; j < n; ++j)
                reduced[i * n + j] -= factor * reduced[row * n + j];
        }
        pivots.push_back(col);
        ++row;
    }
    std::vector<bool> is_pivot(n, false);
    for (std::size_t col : pivots)
        is_pivot[col] = true;
    for (std::size_t free_col = 0; free_col < n; ++free_col) {
        if (is_pivot[free_col])
            continue;
        std::vector<complex_value> vector(n, complex_value(0.0, 0.0));
        vector[free_col] = complex_value(1.0, 0.0);
        for (std::size_t r = 0; r < pivots.size(); ++r)
            vector[pivots[r]] = -reduced[r * n + free_col];
        normalize_complex_vector(vector);
        basis->push_back(std::move(vector));
    }
}

bool complex_eig_core(const std::vector<complex_value> &input, std::size_t n,
                      std::vector<complex_value> *values,
                      std::vector<complex_value> *vectors, bool need_vectors,
                      const char *op, tensor_error *error) {
    values->assign(n, complex_value(0.0, 0.0));
    if (need_vectors)
        vectors->assign(n * n, complex_value(0.0, 0.0));
    if (n == 0)
        return true;
    std::vector<complex_value> schur = input;
    std::vector<complex_value> q;
    if (need_vectors) {
        q.assign(n * n, complex_value(0.0, 0.0));
        for (std::size_t i = 0; i < n; ++i)
            q[i * n + i] = complex_value(1.0, 0.0);
    }
    if (!complex_qr_schur(schur, n, need_vectors ? &q : nullptr,
                          need_vectors, op, error))
        return false;
    for (std::size_t i = 0; i < n; ++i)
        (*values)[i] = schur[i * n + i];
    if (!need_vectors)
        return true;

    double value_scale = 1.0;
    for (const complex_value &value : *values)
        value_scale = std::max(value_scale, std::abs(value));
    const double value_tolerance = 1e-10 * value_scale;
    for (std::size_t k = 0; k < n; ++k) {
        const complex_value lambda = (*values)[k];
        std::vector<complex_value> weights(n, complex_value(0.0, 0.0));
        weights[k] = complex_value(1.0, 0.0);
        bool back_substitution_ok = true;
        for (std::size_t i = k; i-- > 0;) {
            complex_value sum(0.0, 0.0);
            for (std::size_t j = i + 1; j <= k; ++j)
                sum += schur[i * n + j] * weights[j];
            const complex_value denominator = schur[i * n + i] - lambda;
            if (std::abs(denominator) <=
                std::numeric_limits<double>::epsilon() * 1024.0 *
                    std::max(1.0, std::abs(lambda))) {
                back_substitution_ok = false;
                break;
            }
            weights[i] = -sum / denominator;
        }
        std::vector<complex_value> vector(n, complex_value(0.0, 0.0));
        if (back_substitution_ok) {
            for (std::size_t row = 0; row < n; ++row) {
                complex_value sum(0.0, 0.0);
                for (std::size_t col = 0; col < n; ++col)
                    sum += q[row * n + col] * weights[col];
                vector[row] = sum;
            }
        } else {
            std::vector<complex_value> shifted = input;
            for (std::size_t i = 0; i < n; ++i)
                shifted[i * n + i] -= lambda;
            std::vector<std::vector<complex_value>> basis;
            complex_nullspace_basis(shifted, n, &basis);
            bool found = false;
            for (std::vector<complex_value> candidate : basis) {
                for (std::size_t previous = 0; previous < k; ++previous) {
                    if (std::abs((*values)[previous] - lambda) >
                        value_tolerance)
                        continue;
                    complex_value dot(0.0, 0.0);
                    for (std::size_t row = 0; row < n; ++row)
                        dot += std::conj((*vectors)[row * n + previous]) *
                               candidate[row];
                    for (std::size_t row = 0; row < n; ++row)
                        candidate[row] -=
                            dot * (*vectors)[row * n + previous];
                }
                double norm2 = 0.0;
                for (const complex_value &entry : candidate)
                    norm2 += std::norm(entry);
                if (norm2 > 1e-12) {
                    vector = std::move(candidate);
                    found = true;
                    break;
                }
            }
            if (!found) {
                for (std::size_t trial = 0; trial < n && !found; ++trial) {
                    std::vector<complex_value> candidate(
                        n, complex_value(0.0, 0.0));
                    candidate[trial] = complex_value(1.0, 0.0);
                    for (std::size_t previous = 0; previous < k;
                         ++previous) {
                        complex_value dot(0.0, 0.0);
                        for (std::size_t row = 0; row < n; ++row)
                            dot +=
                                std::conj((*vectors)[row * n + previous]) *
                                candidate[row];
                        for (std::size_t row = 0; row < n; ++row)
                            candidate[row] -=
                                dot * (*vectors)[row * n + previous];
                    }
                    double norm2 = 0.0;
                    for (const complex_value &entry : candidate)
                        norm2 += std::norm(entry);
                    if (norm2 > 1e-12) {
                        vector = std::move(candidate);
                        found = true;
                    }
                }
            }
            if (!found) {
                fail_linalg(error, "linalg.convergence",
                            std::string(op) +
                                " could not compute independent eigenvectors");
                return false;
            }
        }
        normalize_complex_vector(vector);
        for (std::size_t row = 0; row < n; ++row)
            (*vectors)[row * n + k] = vector[row];
    }
    return true;
}

} // namespace

bool tensor_eigh(const tensor_storage_ptr &src, tensor_storage_ptr *values_out,
                 tensor_storage_ptr *vectors_out, tensor_error *error) {
    std::size_t n = 0;
    std::vector<double> row_major;
    double max_abs = 0.0;
    if (!read_real_square_matrix(src, "eigh", &n, &row_major, &max_abs, error))
        return false;
    if (n == 2) {
        const double a = row_major[0];
        const double b = row_major[1];
        const double d = row_major[3];
        std::vector<double> values(2, 0.0);
        std::vector<double> vectors(4, 0.0);
        if (b == 0.0) {
            if (a <= d) {
                values[0] = a;
                values[1] = d;
                vectors[0] = 1.0;
                vectors[3] = 1.0;
            } else {
                values[0] = d;
                values[1] = a;
                vectors[2] = 1.0;
                vectors[1] = 1.0;
            }
        } else {
            const double mid = 0.5 * (a + d);
            const double half_diff = 0.5 * (a - d);
            const double delta = std::sqrt(half_diff * half_diff + b * b);
            const double first = mid - delta;
            const double second = mid + delta;
            double x = b;
            double y = first - a;
            double norm = std::sqrt(x * x + y * y);
            if (norm == 0.0) {
                x = first - d;
                y = b;
                norm = std::sqrt(x * x + y * y);
            }
            if (norm != 0.0) {
                x /= norm;
                y /= norm;
            }
            values[0] = first;
            values[1] = second;
            vectors[0] = x;
            vectors[2] = y;
            vectors[1] = -y;
            vectors[3] = x;
        }
        if (!store_matrix(values_out, src->dtype, {n}, values, error))
            return false;
        return store_matrix(vectors_out, src->dtype, {n, n}, vectors,
                            error);
    }
    /* Jacobi 同时旋转矩阵列与特征向量列，统一使用 column-major 连续存储。 */
    std::vector<double> matrix(n * n, 0.0);
    for (std::size_t col = 0; col < n; ++col) {
        for (std::size_t row = 0; row < n; ++row) {
            matrix[col * n + row] =
                row >= col ? row_major[row * n + col]
                           : row_major[col * n + row];
        }
    }

    std::vector<double> vectors(n * n, 0.0);
    for (std::size_t i = 0; i < n; ++i)
        vectors[i * n + i] = 1.0;
    const double tolerance =
        std::max(1.0, max_abs) * static_cast<double>(std::max<std::size_t>(n, 1)) *
        std::numeric_limits<double>::epsilon() * 32.0;
    if (n > 0) {
        bool converged = false;
        const std::size_t max_sweeps = 80;
        for (std::size_t sweep = 0; sweep < max_sweeps; ++sweep) {
            double off_max = 0.0;
            for (std::size_t p = 0; p < n; ++p) {
                for (std::size_t q = p + 1; q < n; ++q) {
                    const double apq = matrix[q * n + p];
                    const double apq_abs = std::fabs(apq);
                    if (apq_abs > off_max)
                        off_max = apq_abs;
                    if (apq_abs <= tolerance) {
                        matrix[q * n + p] = 0.0;
                        matrix[p * n + q] = 0.0;
                        continue;
                    }
                    const double app = matrix[p * n + p];
                    const double aqq = matrix[q * n + q];
                    const double tau = (aqq - app) / (2.0 * apq);
                    double t = 0.0;
                    if (tau >= 0.0)
                        t = 1.0 / (tau + std::sqrt(1.0 + tau * tau));
                    else
                        t = -1.0 / (-tau + std::sqrt(1.0 + tau * tau));
                    const double c = 1.0 / std::sqrt(1.0 + t * t);
                    const double s = t * c;
                    tensor_simd_jacobi_rotate_f64(
                        matrix.data() + p * n, matrix.data() + q * n, n, c,
                        s);
                    for (std::size_t k = 0; k < n; ++k) {
                        if (k == p || k == q)
                            continue;
                        matrix[k * n + p] = matrix[p * n + k];
                        matrix[k * n + q] = matrix[q * n + k];
                    }
                    matrix[p * n + p] =
                        c * c * app - 2.0 * s * c * apq + s * s * aqq;
                    matrix[q * n + q] =
                        s * s * app + 2.0 * s * c * apq + c * c * aqq;
                    matrix[q * n + p] = 0.0;
                    matrix[p * n + q] = 0.0;
                    tensor_simd_jacobi_rotate_f64(
                        vectors.data() + p * n, vectors.data() + q * n, n, c,
                        s);
                }
            }
            if (off_max <= tolerance) {
                converged = true;
                break;
            }
        }
        if (!converged) {
            fail_linalg(error, "linalg.convergence",
                        "eigh did not converge");
            return false;
        }
    }

    std::vector<std::size_t> order(n);
    for (std::size_t i = 0; i < n; ++i)
        order[i] = i;
    std::stable_sort(order.begin(), order.end(),
                     [&matrix, n](std::size_t left, std::size_t right) {
                         return matrix[left * n + left] <
                                matrix[right * n + right];
                     });
    std::vector<double> values(n, 0.0);
    std::vector<double> ordered_vectors(n * n, 0.0);
    for (std::size_t j = 0; j < n; ++j) {
        const std::size_t column = order[j];
        values[j] = matrix[column * n + column];
        for (std::size_t row = 0; row < n; ++row)
            ordered_vectors[row * n + j] = vectors[column * n + row];
    }
    if (!store_matrix(values_out, src->dtype, {n}, values, error))
        return false;
    return store_matrix(vectors_out, src->dtype, {n, n}, ordered_vectors,
                        error);
}

bool tensor_eigvals(const tensor_storage_ptr &src,
                    tensor_storage_ptr *real_out,
                    tensor_storage_ptr *imag_out, tensor_error *error) {
    std::size_t n = 0;
    std::vector<double> matrix;
    double max_abs = 0.0;
    if (!read_real_square_matrix(src, "eigvals", &n, &matrix, &max_abs, error))
        return false;
    std::vector<double> real_parts(n, 0.0);
    std::vector<double> imag_parts(n, 0.0);
    if (n == 2) {
        const double a = matrix[0];
        const double b = matrix[1];
        const double c = matrix[2];
        const double d = matrix[3];
        const double mid = 0.5 * (a + d);
        const double half_diff = 0.5 * (a - d);
        const double disc = half_diff * half_diff + b * c;
        if (disc >= 0.0) {
            const double root = std::sqrt(disc);
            real_parts[0] = mid - root;
            real_parts[1] = mid + root;
        } else {
            const double root = std::sqrt(-disc);
            real_parts[0] = mid;
            real_parts[1] = mid;
            imag_parts[0] = -root;
            imag_parts[1] = root;
        }
    } else {
        std::vector<complex_value> complex_matrix(matrix.size());
        for (std::size_t i = 0; i < matrix.size(); ++i)
            complex_matrix[i] = complex_value(matrix[i], 0.0);
        std::vector<complex_value> values;
        if (!complex_eig_core(complex_matrix, n, &values, nullptr, false,
                              "eigvals", error))
            return false;
        for (std::size_t i = 0; i < n; ++i) {
            real_parts[i] = values[i].real();
            imag_parts[i] = values[i].imag();
        }
    }
    if (!store_matrix(real_out, src->dtype, {n}, real_parts, error))
        return false;
    return store_matrix(imag_out, src->dtype, {n}, imag_parts, error);
}

bool tensor_eig(const tensor_storage_ptr &src,
                tensor_storage_ptr *values_real_out,
                tensor_storage_ptr *values_imag_out,
                tensor_storage_ptr *vectors_real_out,
                tensor_storage_ptr *vectors_imag_out, tensor_error *error) {
    std::size_t n = 0;
    std::vector<double> matrix;
    double max_abs = 0.0;
    if (!read_real_square_matrix(src, "eig", &n, &matrix, &max_abs, error))
        return false;
    std::vector<complex_value> complex_matrix(matrix.size());
    for (std::size_t i = 0; i < matrix.size(); ++i)
        complex_matrix[i] = complex_value(matrix[i], 0.0);
    std::vector<complex_value> values;
    std::vector<complex_value> vectors;
    if (!complex_eig_core(complex_matrix, n, &values, &vectors, true, "eig",
                          error))
        return false;
    std::vector<double> values_real(n, 0.0);
    std::vector<double> values_imag(n, 0.0);
    std::vector<double> vectors_real(n * n, 0.0);
    std::vector<double> vectors_imag(n * n, 0.0);
    for (std::size_t i = 0; i < n; ++i) {
        values_real[i] = values[i].real();
        values_imag[i] = values[i].imag();
    }
    for (std::size_t i = 0; i < n * n; ++i) {
        vectors_real[i] = vectors[i].real();
        vectors_imag[i] = vectors[i].imag();
    }
    if (!store_matrix(values_real_out, src->dtype, {n}, values_real, error))
        return false;
    if (!store_matrix(values_imag_out, src->dtype, {n}, values_imag, error))
        return false;
    if (!store_matrix(vectors_real_out, src->dtype, {n, n}, vectors_real,
                      error))
        return false;
    return store_matrix(vectors_imag_out, src->dtype, {n, n}, vectors_imag,
                        error);
}

bool tensor_complex_solve(const tensor_storage_ptr &a_real,
                          const tensor_storage_ptr &a_imag,
                          const tensor_storage_ptr &b_real,
                          const tensor_storage_ptr &b_imag,
                          tensor_storage_ptr *out_real,
                          tensor_storage_ptr *out_imag,
                          tensor_error *error) {
    std::size_t a_rows = 0, a_cols = 0, b_rows = 0, b_cols = 0;
    std::vector<complex_value> a;
    std::vector<complex_value> b;
    double max_abs_a = 0.0, max_abs_b = 0.0;
    if (!read_complex_parts(a_real, a_imag, "complex_solve", &a_rows,
                            &a_cols, &a, &max_abs_a, error))
        return false;
    if (!read_complex_parts(b_real, b_imag, "complex_solve", &b_rows,
                            &b_cols, &b, &max_abs_b, error))
        return false;
    (void)max_abs_b;
    if (a_rows != a_cols) {
        fail_linalg(error, "linalg.not_square",
                    "complex_solve requires a square matrix");
        return false;
    }
    if (b_rows != a_rows) {
        fail_linalg(error, "tensor.shape_mismatch",
                    "complex_solve RHS row count does not match");
        return false;
    }
    std::vector<complex_value> solution;
    if (!complex_solve_linear(a, a_rows, b, b_cols, max_abs_a,
                              a_real->dtype, &solution,
                              "complex_solve singular matrix", error))
        return false;
    return store_complex_parts(solution, a_real->dtype, {a_rows, b_cols},
                               out_real, out_imag, error);
}

bool tensor_complex_inverse(const tensor_storage_ptr &a_real,
                            const tensor_storage_ptr &a_imag,
                            tensor_storage_ptr *out_real,
                            tensor_storage_ptr *out_imag,
                            tensor_error *error) {
    std::size_t rows = 0, cols = 0;
    std::vector<complex_value> a;
    double max_abs_a = 0.0;
    if (!read_complex_parts(a_real, a_imag, "complex_inverse", &rows, &cols,
                            &a, &max_abs_a, error))
        return false;
    if (rows != cols) {
        fail_linalg(error, "linalg.not_square",
                    "complex_inverse requires a square matrix");
        return false;
    }
    const std::size_t n = rows;
    std::vector<complex_value> identity(n * n, complex_value(0.0, 0.0));
    for (std::size_t i = 0; i < n; ++i)
        identity[i * n + i] = complex_value(1.0, 0.0);
    std::vector<complex_value> solution;
    if (!complex_solve_linear(a, n, identity, n, max_abs_a, a_real->dtype,
                              &solution, "complex_inverse singular matrix",
                              error))
        return false;
    return store_complex_parts(solution, a_real->dtype, {n, n}, out_real,
                               out_imag, error);
}

bool tensor_complex_det(const tensor_storage_ptr &a_real,
                        const tensor_storage_ptr &a_imag,
                        tensor_storage_ptr *out_real,
                        tensor_storage_ptr *out_imag,
                        tensor_error *error) {
    std::size_t rows = 0, cols = 0;
    std::vector<complex_value> a;
    double max_abs_a = 0.0;
    if (!read_complex_parts(a_real, a_imag, "complex_det", &rows, &cols, &a,
                            &max_abs_a, error))
        return false;
    if (rows != cols) {
        fail_linalg(error, "linalg.not_square",
                    "complex_det requires a square matrix");
        return false;
    }
    complex_value determinant(1.0, 0.0);
    if (!complex_determinant(a, rows, max_abs_a, a_real->dtype, &determinant,
                             error))
        return false;
    return store_complex_parts({determinant}, a_real->dtype, {1}, out_real,
                               out_imag, error);
}

bool tensor_complex_eig(const tensor_storage_ptr &a_real,
                        const tensor_storage_ptr &a_imag,
                        tensor_storage_ptr *values_real_out,
                        tensor_storage_ptr *values_imag_out,
                        tensor_storage_ptr *vectors_real_out,
                        tensor_storage_ptr *vectors_imag_out,
                        tensor_error *error) {
    std::size_t rows = 0, cols = 0;
    std::vector<complex_value> matrix;
    double max_abs_a = 0.0;
    if (!read_complex_parts(a_real, a_imag, "complex_eig", &rows, &cols,
                            &matrix, &max_abs_a, error))
        return false;
    (void)max_abs_a;
    if (rows != cols) {
        fail_linalg(error, "linalg.not_square",
                    "complex_eig requires a square matrix");
        return false;
    }
    const std::size_t n = rows;
    std::vector<complex_value> values;
    std::vector<complex_value> vectors;
    if (!complex_eig_core(matrix, n, &values, &vectors, true, "complex_eig",
                          error))
        return false;
    if (!store_complex_parts(values, a_real->dtype, {n}, values_real_out,
                             values_imag_out, error))
        return false;
    return store_complex_parts(vectors, a_real->dtype, {n, n},
                               vectors_real_out, vectors_imag_out, error);
}

bool tensor_complex_eigvals(const tensor_storage_ptr &a_real,
                            const tensor_storage_ptr &a_imag,
                            tensor_storage_ptr *values_real_out,
                            tensor_storage_ptr *values_imag_out,
                            tensor_error *error) {
    std::size_t rows = 0, cols = 0;
    std::vector<complex_value> matrix;
    double max_abs_a = 0.0;
    if (!read_complex_parts(a_real, a_imag, "complex_eigvals", &rows, &cols,
                            &matrix, &max_abs_a, error))
        return false;
    (void)max_abs_a;
    if (rows != cols) {
        fail_linalg(error, "linalg.not_square",
                    "complex_eigvals requires a square matrix");
        return false;
    }
    std::vector<complex_value> values;
    if (!complex_eig_core(matrix, rows, &values, nullptr, false,
                          "complex_eigvals", error))
        return false;
    return store_complex_parts(values, a_real->dtype, {rows}, values_real_out,
                               values_imag_out, error);
}
