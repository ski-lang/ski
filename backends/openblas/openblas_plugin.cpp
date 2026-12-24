#include "ski_tensor_plugin.h"

#include <cblas.h>

#include <algorithm>
#include <complex>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <type_traits>
#include <vector>

extern "C" {
void dgeqrf_(const int *m, const int *n, double *a, const int *lda, double *tau,
             double *work, const int *lwork, int *info);
void dorgqr_(const int *m, const int *n, const int *k, double *a,
             const int *lda, const double *tau, double *work,
             const int *lwork, int *info);
void dgesvd_(const char *jobu, const char *jobvt, const int *m,
             const int *n, double *a, const int *lda, double *s, double *u,
             const int *ldu, double *vt, const int *ldvt, double *work,
             const int *lwork, int *info);
void dsyev_(const char *jobz, const char *uplo, const int *n, double *a,
            const int *lda, double *w, double *work, const int *lwork,
            int *info);
void dgeev_(const char *jobvl, const char *jobvr, const int *n, double *a,
            const int *lda, double *wr, double *wi, double *vl,
            const int *ldvl, double *vr, const int *ldvr, double *work,
            const int *lwork, int *info);
void sgeqrf_(const int *m, const int *n, float *a, const int *lda, float *tau,
             float *work, const int *lwork, int *info);
void sorgqr_(const int *m, const int *n, const int *k, float *a,
             const int *lda, const float *tau, float *work,
             const int *lwork, int *info);
void sgesvd_(const char *jobu, const char *jobvt, const int *m,
             const int *n, float *a, const int *lda, float *s, float *u,
             const int *ldu, float *vt, const int *ldvt, float *work,
             const int *lwork, int *info);
void ssyev_(const char *jobz, const char *uplo, const int *n, float *a,
            const int *lda, float *w, float *work, const int *lwork,
            int *info);
void sgeev_(const char *jobvl, const char *jobvr, const int *n, float *a,
            const int *lda, float *wr, float *wi, float *vl,
            const int *ldvl, float *vr, const int *ldvr, float *work,
            const int *lwork, int *info);
void dgesv_(const int *n, const int *nrhs, double *a, const int *lda,
            int *ipiv, double *b, const int *ldb, int *info);
void sgesv_(const int *n, const int *nrhs, float *a, const int *lda,
            int *ipiv, float *b, const int *ldb, int *info);
void dgetrf_(const int *m, const int *n, double *a, const int *lda,
             int *ipiv, int *info);
void sgetrf_(const int *m, const int *n, float *a, const int *lda,
             int *ipiv, int *info);
void dpotrf_(const char *uplo, const int *n, double *a, const int *lda,
             int *info);
void spotrf_(const char *uplo, const int *n, float *a, const int *lda,
             int *info);
void dgels_(const char *trans, const int *m, const int *n, const int *nrhs,
            double *a, const int *lda, double *b, const int *ldb,
            double *work, const int *lwork, int *info);
void sgels_(const char *trans, const int *m, const int *n, const int *nrhs,
            float *a, const int *lda, float *b, const int *ldb,
            float *work, const int *lwork, int *info);
void zgesv_(const int *n, const int *nrhs, void *a, const int *lda,
            int *ipiv, void *b, const int *ldb, int *info);
void cgesv_(const int *n, const int *nrhs, void *a, const int *lda,
            int *ipiv, void *b, const int *ldb, int *info);
void zgetrf_(const int *m, const int *n, void *a, const int *lda,
             int *ipiv, int *info);
void cgetrf_(const int *m, const int *n, void *a, const int *lda,
             int *ipiv, int *info);
void zgeev_(const char *jobvl, const char *jobvr, const int *n, void *a,
            const int *lda, void *w, void *vl, const int *ldvl, void *vr,
            const int *ldvr, void *work, const int *lwork, double *rwork,
            int *info);
void cgeev_(const char *jobvl, const char *jobvr, const int *n, void *a,
            const int *lda, void *w, void *vl, const int *ldvl, void *vr,
            const int *ldvr, void *work, const int *lwork, float *rwork,
            int *info);
}

namespace {

ski_tensor_status fail(ski_tensor_error *error, const char *kind,
                         const char *message) {
    if (error && !error->kind) {
        error->kind = kind;
        error->message = message;
    }
    return SKI_TENSOR_ERROR;
}

bool matrix_info(const ski_tensor_api *api, const ski_tensor *tensor,
                 int dtype, std::size_t *rows, std::size_t *cols,
                 const void **data, ski_tensor_error *error) {
    if (api->rank(tensor) != 2) {
        fail(error, "tensor.rank", "openblas op requires rank-2 tensors");
        return false;
    }
    if (api->dtype(tensor) != dtype) {
        fail(error, "tensor.unsupported_dtype",
             "openblas op does not support this tensor dtype");
        return false;
    }
    const std::int64_t *shape = api->shape(tensor);
    const std::int64_t *strides = api->strides(tensor);
    if (!shape || !strides) {
        fail(error, "tensor.op_invalid",
             "openblas op requires tensor shape and strides");
        return false;
    }
    if (shape[0] < 0 || shape[1] < 0) {
        fail(error, "tensor.shape",
             "openblas op requires non-negative tensor dimensions");
        return false;
    }
    if (strides[0] != shape[1] || strides[1] != 1) {
        fail(error, "tensor.not_contiguous",
             "openblas op requires contiguous rank-2 tensors");
        return false;
    }
    *rows = static_cast<std::size_t>(shape[0]);
    *cols = static_cast<std::size_t>(shape[1]);
    *data = api->data(tensor);
    if (!*data) {
        fail(error, "tensor.op_invalid",
             "openblas op requires host-accessible tensor data");
        return false;
    }
    return true;
}

template <typename T>
ski_tensor_status matmul_impl(const ski_tensor_api *api,
                                const ski_tensor *const *inputs,
                                size_t input_count,
                                const ski_tensor_options *options,
                                ski_tensor **outputs, size_t output_count,
                                int dtype, ski_tensor_error *error) {
    (void)options;
    if (input_count != 2 || output_count != 1)
        return fail(error, "tensor.op_arity",
                    "openblas.matmul expects two inputs and one output");
    if (!inputs || !inputs[0] || !inputs[1] || !outputs)
        return fail(error, "tensor.op_invalid",
                    "openblas.matmul received a null tensor");

    std::size_t m = 0, k = 0, k2 = 0, n = 0;
    const void *left = nullptr;
    const void *right = nullptr;
    if (!matrix_info(api, inputs[0], dtype, &m, &k, &left, error) ||
        !matrix_info(api, inputs[1], dtype, &k2, &n, &right, error))
        return fail(error, "tensor.not_contiguous",
                    "openblas.matmul requires contiguous rank-2 tensors");
    if (k != k2)
        return fail(error, "tensor.shape_mismatch",
                    "openblas.matmul inner dimensions do not match");
    if (m > static_cast<std::size_t>(std::numeric_limits<int>::max()) ||
        n > static_cast<std::size_t>(std::numeric_limits<int>::max()) ||
        k > static_cast<std::size_t>(std::numeric_limits<int>::max()))
        return fail(error, "tensor.overflow",
                    "openblas.matmul dimensions exceed CBLAS limits");

    const std::int64_t shape[2] = {
        static_cast<std::int64_t>(m), static_cast<std::int64_t>(n)};
    ski_tensor *result = api->create(dtype, 2, shape, error);
    if (!result)
        return SKI_TENSOR_ERROR;
    T *out = static_cast<T *>(api->mutable_data(result));
    if (!out) {
        api->release(result);
        return fail(error, "tensor.op_invalid",
                    "openblas.matmul cannot access output data");
    }

    cblas_dgemm(CblasRowMajor, CblasNoTrans, CblasNoTrans,
                static_cast<int>(m), static_cast<int>(n),
                static_cast<int>(k), 1.0, static_cast<const double *>(left),
                static_cast<int>(k), static_cast<const double *>(right),
                static_cast<int>(n), 0.0, static_cast<double *>(out),
                static_cast<int>(n));
    outputs[0] = result;
    return SKI_TENSOR_OK;
}

ski_tensor_status matmul_f64(const ski_tensor_api *api,
                               const ski_tensor *const *inputs,
                               size_t input_count,
                               const ski_tensor_options *options,
                               ski_tensor **outputs, size_t output_count,
                               void *user_data, ski_tensor_error *error) {
    (void)user_data;
    return matmul_impl<double>(api, inputs, input_count, options, outputs,
                               output_count, SKI_TENSOR_F64, error);
}

ski_tensor_status matmul_f32(const ski_tensor_api *api,
                               const ski_tensor *const *inputs,
                               size_t input_count,
                               const ski_tensor_options *options,
                               ski_tensor **outputs, size_t output_count,
                               void *user_data, ski_tensor_error *error) {
    (void)options;
    (void)user_data;
    if (input_count != 2 || output_count != 1)
        return fail(error, "tensor.op_arity",
                    "openblas.matmul_f32 expects two inputs and one output");
    if (!inputs || !inputs[0] || !inputs[1] || !outputs)
        return fail(error, "tensor.op_invalid",
                    "openblas.matmul_f32 received a null tensor");

    std::size_t m = 0, k = 0, k2 = 0, n = 0;
    const void *left = nullptr;
    const void *right = nullptr;
    if (!matrix_info(api, inputs[0], SKI_TENSOR_F32, &m, &k, &left, error) ||
        !matrix_info(api, inputs[1], SKI_TENSOR_F32, &k2, &n, &right,
                     error))
        return fail(error, "tensor.not_contiguous",
                    "openblas.matmul_f32 requires contiguous rank-2 tensors");
    if (k != k2)
        return fail(error, "tensor.shape_mismatch",
                    "openblas.matmul_f32 inner dimensions do not match");
    if (m > static_cast<std::size_t>(std::numeric_limits<int>::max()) ||
        n > static_cast<std::size_t>(std::numeric_limits<int>::max()) ||
        k > static_cast<std::size_t>(std::numeric_limits<int>::max()))
        return fail(error, "tensor.overflow",
                    "openblas.matmul_f32 dimensions exceed CBLAS limits");

    const std::int64_t shape[2] = {
        static_cast<std::int64_t>(m), static_cast<std::int64_t>(n)};
    ski_tensor *result = api->create(SKI_TENSOR_F32, 2, shape, error);
    if (!result)
        return SKI_TENSOR_ERROR;
    float *out = static_cast<float *>(api->mutable_data(result));
    if (!out) {
        api->release(result);
        return fail(error, "tensor.op_invalid",
                    "openblas.matmul_f32 cannot access output data");
    }

    cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasNoTrans,
                static_cast<int>(m), static_cast<int>(n),
                static_cast<int>(k), 1.0f,
                static_cast<const float *>(left), static_cast<int>(k),
                static_cast<const float *>(right), static_cast<int>(n), 0.0f,
                out, static_cast<int>(n));
    outputs[0] = result;
    return SKI_TENSOR_OK;
}

ski_tensor_status qr(const ski_tensor_api *api,
                       const ski_tensor *const *inputs,
                       size_t input_count,
                       const ski_tensor_options *options,
                       ski_tensor **outputs, size_t output_count,
                       void *user_data, ski_tensor_error *error) {
    (void)options;
    (void)user_data;
    if (input_count != 1 || output_count != 2)
        return fail(error, "tensor.op_arity",
                    "qr expects one input and two outputs");
    if (!inputs || !inputs[0] || !outputs)
        return fail(error, "tensor.op_invalid",
                    "qr received a null tensor");

    std::size_t m = 0, n = 0;
    const void *source = nullptr;
    if (!matrix_info(api, inputs[0], SKI_TENSOR_F64, &m, &n, &source, error))
        return fail(error, "tensor.not_contiguous",
                    "qr requires a contiguous rank-2 f64 tensor");
    if (m > static_cast<std::size_t>(std::numeric_limits<int>::max()) ||
        n > static_cast<std::size_t>(std::numeric_limits<int>::max()))
        return fail(error, "tensor.overflow",
                    "qr dimensions exceed LAPACK limits");

    const std::size_t k = std::min(m, n);
    const int m_i = static_cast<int>(m);
    const int n_i = static_cast<int>(n);
    const int k_i = static_cast<int>(k);

    const std::int64_t q_shape[2] = {
        static_cast<std::int64_t>(m), static_cast<std::int64_t>(k)};
    const std::int64_t r_shape[2] = {
        static_cast<std::int64_t>(k), static_cast<std::int64_t>(n)};
    ski_tensor *q_out = api->create(SKI_TENSOR_F64, 2, q_shape, error);
    ski_tensor *r_out = api->create(SKI_TENSOR_F64, 2, r_shape, error);
    if (!q_out || !r_out) {
        if (q_out)
            api->release(q_out);
        if (r_out)
            api->release(r_out);
        return SKI_TENSOR_ERROR;
    }

    double *q_data = static_cast<double *>(api->mutable_data(q_out));
    double *r_data = static_cast<double *>(api->mutable_data(r_out));
    if ((!q_data && m * k != 0) || (!r_data && k * n != 0)) {
        api->release(q_out);
        api->release(r_out);
        return fail(error, "tensor.op_invalid", "qr cannot access output data");
    }

    if (k == 0) {
        outputs[0] = q_out;
        outputs[1] = r_out;
        return SKI_TENSOR_OK;
    }

    std::vector<double> a(m * n);
    const double *input = static_cast<const double *>(source);
    for (std::size_t i = 0; i < m; ++i)
        for (std::size_t j = 0; j < n; ++j)
            a[j * m + i] = input[i * n + j];

    std::vector<double> tau(k);
    int info = 0;
    int lwork = -1;
    double work_query = 0.0;
    dgeqrf_(&m_i, &n_i, a.data(), &m_i, tau.data(), &work_query, &lwork,
            &info);
    if (info != 0) {
        api->release(q_out);
        api->release(r_out);
        return fail(error, "linalg.qr", "dgeqrf workspace query failed");
    }
    lwork = std::max(1, static_cast<int>(work_query));
    std::vector<double> work(static_cast<std::size_t>(lwork));
    dgeqrf_(&m_i, &n_i, a.data(), &m_i, tau.data(), work.data(), &lwork,
            &info);
    if (info != 0) {
        api->release(q_out);
        api->release(r_out);
        return fail(error, "linalg.qr", "dgeqrf failed");
    }

    for (std::size_t i = 0; i < k; ++i)
        for (std::size_t j = 0; j < n; ++j)
            r_data[i * n + j] = i <= j ? a[j * m + i] : 0.0;

    std::vector<double> q_column_major(m * k);
    for (std::size_t j = 0; j < k; ++j)
        for (std::size_t i = 0; i < m; ++i)
            q_column_major[j * m + i] = a[j * m + i];

    lwork = -1;
    work_query = 0.0;
    dorgqr_(&m_i, &k_i, &k_i, q_column_major.data(), &m_i, tau.data(),
            &work_query, &lwork, &info);
    if (info != 0) {
        api->release(q_out);
        api->release(r_out);
        return fail(error, "linalg.qr", "dorgqr workspace query failed");
    }
    lwork = std::max(1, static_cast<int>(work_query));
    work.assign(static_cast<std::size_t>(lwork), 0.0);
    dorgqr_(&m_i, &k_i, &k_i, q_column_major.data(), &m_i, tau.data(),
            work.data(), &lwork, &info);
    if (info != 0) {
        api->release(q_out);
        api->release(r_out);
        return fail(error, "linalg.qr", "dorgqr failed");
    }

    for (std::size_t i = 0; i < m; ++i)
        for (std::size_t j = 0; j < k; ++j)
            q_data[i * k + j] = q_column_major[j * m + i];

    outputs[0] = q_out;
    outputs[1] = r_out;
    return SKI_TENSOR_OK;
}

ski_tensor_status qr_f32(const ski_tensor_api *api,
                           const ski_tensor *const *inputs,
                           size_t input_count,
                           const ski_tensor_options *options,
                           ski_tensor **outputs, size_t output_count,
                           void *user_data, ski_tensor_error *error) {
    (void)options;
    (void)user_data;
    if (input_count != 1 || output_count != 2)
        return fail(error, "tensor.op_arity",
                    "qr_f32 expects one input and two outputs");
    if (!inputs || !inputs[0] || !outputs)
        return fail(error, "tensor.op_invalid",
                    "qr_f32 received a null tensor");

    std::size_t m = 0, n = 0;
    const void *source = nullptr;
    if (!matrix_info(api, inputs[0], SKI_TENSOR_F32, &m, &n, &source, error))
        return fail(error, "tensor.not_contiguous",
                    "qr_f32 requires a contiguous rank-2 f32 tensor");
    if (m > static_cast<std::size_t>(std::numeric_limits<int>::max()) ||
        n > static_cast<std::size_t>(std::numeric_limits<int>::max()))
        return fail(error, "tensor.overflow",
                    "qr_f32 dimensions exceed LAPACK limits");

    const std::size_t k = std::min(m, n);
    const int m_i = static_cast<int>(m);
    const int n_i = static_cast<int>(n);
    const int k_i = static_cast<int>(k);

    const std::int64_t q_shape[2] = {
        static_cast<std::int64_t>(m), static_cast<std::int64_t>(k)};
    const std::int64_t r_shape[2] = {
        static_cast<std::int64_t>(k), static_cast<std::int64_t>(n)};
    ski_tensor *q_out = api->create(SKI_TENSOR_F32, 2, q_shape, error);
    ski_tensor *r_out = api->create(SKI_TENSOR_F32, 2, r_shape, error);
    if (!q_out || !r_out) {
        if (q_out)
            api->release(q_out);
        if (r_out)
            api->release(r_out);
        return SKI_TENSOR_ERROR;
    }

    float *q_data = static_cast<float *>(api->mutable_data(q_out));
    float *r_data = static_cast<float *>(api->mutable_data(r_out));
    if ((!q_data && m * k != 0) || (!r_data && k * n != 0)) {
        api->release(q_out);
        api->release(r_out);
        return fail(error, "tensor.op_invalid",
                    "qr_f32 cannot access output data");
    }

    if (k == 0) {
        outputs[0] = q_out;
        outputs[1] = r_out;
        return SKI_TENSOR_OK;
    }

    std::vector<float> a(m * n);
    const float *input = static_cast<const float *>(source);
    for (std::size_t i = 0; i < m; ++i)
        for (std::size_t j = 0; j < n; ++j)
            a[j * m + i] = input[i * n + j];

    std::vector<float> tau(k);
    int info = 0;
    int lwork = -1;
    float work_query = 0.0f;
    sgeqrf_(&m_i, &n_i, a.data(), &m_i, tau.data(), &work_query, &lwork,
            &info);
    if (info != 0) {
        api->release(q_out);
        api->release(r_out);
        return fail(error, "linalg.qr", "sgeqrf workspace query failed");
    }
    lwork = std::max(1, static_cast<int>(work_query));
    std::vector<float> work(static_cast<std::size_t>(lwork));
    sgeqrf_(&m_i, &n_i, a.data(), &m_i, tau.data(), work.data(), &lwork,
            &info);
    if (info != 0) {
        api->release(q_out);
        api->release(r_out);
        return fail(error, "linalg.qr", "sgeqrf failed");
    }

    for (std::size_t i = 0; i < k; ++i)
        for (std::size_t j = 0; j < n; ++j)
            r_data[i * n + j] = i <= j ? a[j * m + i] : 0.0f;

    std::vector<float> q_column_major(m * k);
    for (std::size_t j = 0; j < k; ++j)
        for (std::size_t i = 0; i < m; ++i)
            q_column_major[j * m + i] = a[j * m + i];

    lwork = -1;
    work_query = 0.0f;
    sorgqr_(&m_i, &k_i, &k_i, q_column_major.data(), &m_i, tau.data(),
            &work_query, &lwork, &info);
    if (info != 0) {
        api->release(q_out);
        api->release(r_out);
        return fail(error, "linalg.qr", "sorgqr workspace query failed");
    }
    lwork = std::max(1, static_cast<int>(work_query));
    work.assign(static_cast<std::size_t>(lwork), 0.0f);
    sorgqr_(&m_i, &k_i, &k_i, q_column_major.data(), &m_i, tau.data(),
            work.data(), &lwork, &info);
    if (info != 0) {
        api->release(q_out);
        api->release(r_out);
        return fail(error, "linalg.qr", "sorgqr failed");
    }

    for (std::size_t i = 0; i < m; ++i)
        for (std::size_t j = 0; j < k; ++j)
            q_data[i * k + j] = q_column_major[j * m + i];

    outputs[0] = q_out;
    outputs[1] = r_out;
    return SKI_TENSOR_OK;
}

ski_tensor_status svd(const ski_tensor_api *api,
                        const ski_tensor *const *inputs,
                        size_t input_count,
                        const ski_tensor_options *options,
                        ski_tensor **outputs, size_t output_count,
                        void *user_data, ski_tensor_error *error) {
    (void)options;
    (void)user_data;
    if (input_count != 1 || output_count != 3)
        return fail(error, "tensor.op_arity",
                    "svd expects one input and three outputs");
    if (!inputs || !inputs[0] || !outputs)
        return fail(error, "tensor.op_invalid",
                    "svd received a null tensor");

    std::size_t m = 0, n = 0;
    const void *source = nullptr;
    if (!matrix_info(api, inputs[0], SKI_TENSOR_F64, &m, &n, &source, error))
        return fail(error, "tensor.not_contiguous",
                    "svd requires a contiguous rank-2 f64 tensor");
    if (m > static_cast<std::size_t>(std::numeric_limits<int>::max()) ||
        n > static_cast<std::size_t>(std::numeric_limits<int>::max()))
        return fail(error, "tensor.overflow",
                    "svd dimensions exceed LAPACK limits");

    const std::size_t k = std::min(m, n);
    const int m_i = static_cast<int>(m);
    const int n_i = static_cast<int>(n);
    const int k_i = static_cast<int>(k);

    const std::int64_t u_shape[2] = {
        static_cast<std::int64_t>(m), static_cast<std::int64_t>(k)};
    const std::int64_t s_shape[1] = {static_cast<std::int64_t>(k)};
    const std::int64_t vt_shape[2] = {
        static_cast<std::int64_t>(k), static_cast<std::int64_t>(n)};
    ski_tensor *u_out = api->create(SKI_TENSOR_F64, 2, u_shape, error);
    ski_tensor *s_out = api->create(SKI_TENSOR_F64, 1, s_shape, error);
    ski_tensor *vt_out = api->create(SKI_TENSOR_F64, 2, vt_shape, error);
    if (!u_out || !s_out || !vt_out) {
        if (u_out)
            api->release(u_out);
        if (s_out)
            api->release(s_out);
        if (vt_out)
            api->release(vt_out);
        return SKI_TENSOR_ERROR;
    }

    double *u_data = static_cast<double *>(api->mutable_data(u_out));
    double *s_data = static_cast<double *>(api->mutable_data(s_out));
    double *vt_data = static_cast<double *>(api->mutable_data(vt_out));
    if ((!u_data && m * k != 0) || (!s_data && k != 0) ||
        (!vt_data && k * n != 0)) {
        api->release(u_out);
        api->release(s_out);
        api->release(vt_out);
        return fail(error, "tensor.op_invalid", "svd cannot access output data");
    }

    if (k == 0) {
        outputs[0] = u_out;
        outputs[1] = s_out;
        outputs[2] = vt_out;
        return SKI_TENSOR_OK;
    }

    std::vector<double> a(m * n);
    const double *input = static_cast<const double *>(source);
    for (std::size_t i = 0; i < m; ++i)
        for (std::size_t j = 0; j < n; ++j)
            a[j * m + i] = input[i * n + j];

    std::vector<double> singular(k);
    std::vector<double> u_column_major(m * k);
    std::vector<double> vt_column_major(k * n);
    char jobu = 'S';
    char jobvt = 'S';
    int info = 0;
    int lwork = -1;
    double work_query = 0.0;
    dgesvd_(&jobu, &jobvt, &m_i, &n_i, a.data(), &m_i, singular.data(),
            u_column_major.data(), &m_i, vt_column_major.data(), &k_i,
            &work_query, &lwork, &info);
    if (info != 0) {
        api->release(u_out);
        api->release(s_out);
        api->release(vt_out);
        return fail(error, "linalg.svd", "dgesvd workspace query failed");
    }
    lwork = std::max(1, static_cast<int>(work_query));
    std::vector<double> work(static_cast<std::size_t>(lwork));
    dgesvd_(&jobu, &jobvt, &m_i, &n_i, a.data(), &m_i, singular.data(),
            u_column_major.data(), &m_i, vt_column_major.data(), &k_i,
            work.data(), &lwork, &info);
    if (info != 0) {
        api->release(u_out);
        api->release(s_out);
        api->release(vt_out);
        return fail(error, "linalg.svd", "dgesvd failed");
    }

    for (std::size_t i = 0; i < m; ++i)
        for (std::size_t j = 0; j < k; ++j)
            u_data[i * k + j] = u_column_major[j * m + i];
    for (std::size_t i = 0; i < k; ++i)
        s_data[i] = singular[i];
    for (std::size_t i = 0; i < k; ++i)
        for (std::size_t j = 0; j < n; ++j)
            vt_data[i * n + j] = vt_column_major[j * k + i];

    outputs[0] = u_out;
    outputs[1] = s_out;
    outputs[2] = vt_out;
    return SKI_TENSOR_OK;
}

ski_tensor_status svd_f32(const ski_tensor_api *api,
                            const ski_tensor *const *inputs,
                            size_t input_count,
                            const ski_tensor_options *options,
                            ski_tensor **outputs, size_t output_count,
                            void *user_data, ski_tensor_error *error) {
    (void)options;
    (void)user_data;
    if (input_count != 1 || output_count != 3)
        return fail(error, "tensor.op_arity",
                    "svd_f32 expects one input and three outputs");
    if (!inputs || !inputs[0] || !outputs)
        return fail(error, "tensor.op_invalid",
                    "svd_f32 received a null tensor");

    std::size_t m = 0, n = 0;
    const void *source = nullptr;
    if (!matrix_info(api, inputs[0], SKI_TENSOR_F32, &m, &n, &source, error))
        return fail(error, "tensor.not_contiguous",
                    "svd_f32 requires a contiguous rank-2 f32 tensor");
    if (m > static_cast<std::size_t>(std::numeric_limits<int>::max()) ||
        n > static_cast<std::size_t>(std::numeric_limits<int>::max()))
        return fail(error, "tensor.overflow",
                    "svd_f32 dimensions exceed LAPACK limits");

    const std::size_t k = std::min(m, n);
    const int m_i = static_cast<int>(m);
    const int n_i = static_cast<int>(n);
    const int k_i = static_cast<int>(k);

    const std::int64_t u_shape[2] = {
        static_cast<std::int64_t>(m), static_cast<std::int64_t>(k)};
    const std::int64_t s_shape[1] = {static_cast<std::int64_t>(k)};
    const std::int64_t vt_shape[2] = {
        static_cast<std::int64_t>(k), static_cast<std::int64_t>(n)};
    ski_tensor *u_out = api->create(SKI_TENSOR_F32, 2, u_shape, error);
    ski_tensor *s_out = api->create(SKI_TENSOR_F32, 1, s_shape, error);
    ski_tensor *vt_out = api->create(SKI_TENSOR_F32, 2, vt_shape, error);
    if (!u_out || !s_out || !vt_out) {
        if (u_out)
            api->release(u_out);
        if (s_out)
            api->release(s_out);
        if (vt_out)
            api->release(vt_out);
        return SKI_TENSOR_ERROR;
    }

    float *u_data = static_cast<float *>(api->mutable_data(u_out));
    float *s_data = static_cast<float *>(api->mutable_data(s_out));
    float *vt_data = static_cast<float *>(api->mutable_data(vt_out));
    if ((!u_data && m * k != 0) || (!s_data && k != 0) ||
        (!vt_data && k * n != 0)) {
        api->release(u_out);
        api->release(s_out);
        api->release(vt_out);
        return fail(error, "tensor.op_invalid",
                    "svd_f32 cannot access output data");
    }

    if (k == 0) {
        outputs[0] = u_out;
        outputs[1] = s_out;
        outputs[2] = vt_out;
        return SKI_TENSOR_OK;
    }

    std::vector<float> a(m * n);
    const float *input = static_cast<const float *>(source);
    for (std::size_t i = 0; i < m; ++i)
        for (std::size_t j = 0; j < n; ++j)
            a[j * m + i] = input[i * n + j];

    std::vector<float> singular(k);
    std::vector<float> u_column_major(m * k);
    std::vector<float> vt_column_major(k * n);
    char jobu = 'S';
    char jobvt = 'S';
    int info = 0;
    int lwork = -1;
    float work_query = 0.0f;
    sgesvd_(&jobu, &jobvt, &m_i, &n_i, a.data(), &m_i, singular.data(),
            u_column_major.data(), &m_i, vt_column_major.data(), &k_i,
            &work_query, &lwork, &info);
    if (info != 0) {
        api->release(u_out);
        api->release(s_out);
        api->release(vt_out);
        return fail(error, "linalg.svd", "sgesvd workspace query failed");
    }
    lwork = std::max(1, static_cast<int>(work_query));
    std::vector<float> work(static_cast<std::size_t>(lwork));
    sgesvd_(&jobu, &jobvt, &m_i, &n_i, a.data(), &m_i, singular.data(),
            u_column_major.data(), &m_i, vt_column_major.data(), &k_i,
            work.data(), &lwork, &info);
    if (info != 0) {
        api->release(u_out);
        api->release(s_out);
        api->release(vt_out);
        return fail(error, "linalg.svd", "sgesvd failed");
    }

    for (std::size_t i = 0; i < m; ++i)
        for (std::size_t j = 0; j < k; ++j)
            u_data[i * k + j] = u_column_major[j * m + i];
    for (std::size_t i = 0; i < k; ++i)
        s_data[i] = singular[i];
    for (std::size_t i = 0; i < k; ++i)
        for (std::size_t j = 0; j < n; ++j)
            vt_data[i * n + j] = vt_column_major[j * k + i];

    outputs[0] = u_out;
    outputs[1] = s_out;
    outputs[2] = vt_out;
    return SKI_TENSOR_OK;
}

ski_tensor_status eigh(const ski_tensor_api *api,
                         const ski_tensor *const *inputs,
                         size_t input_count,
                         const ski_tensor_options *options,
                         ski_tensor **outputs, size_t output_count,
                         void *user_data, ski_tensor_error *error) {
    (void)options;
    (void)user_data;
    if (input_count != 1 || output_count != 2)
        return fail(error, "tensor.op_arity",
                    "eigh expects one input and two outputs");
    if (!inputs || !inputs[0] || !outputs)
        return fail(error, "tensor.op_invalid",
                    "eigh received a null tensor");

    std::size_t rows = 0, cols = 0;
    const void *source = nullptr;
    if (!matrix_info(api, inputs[0], SKI_TENSOR_F64, &rows, &cols, &source,
                     error))
        return fail(error, "tensor.not_contiguous",
                    "eigh requires a contiguous rank-2 f64 tensor");
    if (rows != cols)
        return fail(error, "linalg.not_square",
                    "eigh requires a square matrix");
    if (rows > static_cast<std::size_t>(std::numeric_limits<int>::max()))
        return fail(error, "tensor.overflow",
                    "eigh dimension exceeds LAPACK limits");

    const std::size_t n = rows;
    const int n_i = static_cast<int>(n);
    const std::int64_t values_shape[1] = {static_cast<std::int64_t>(n)};
    const std::int64_t vectors_shape[2] = {
        static_cast<std::int64_t>(n), static_cast<std::int64_t>(n)};
    ski_tensor *values_out =
        api->create(SKI_TENSOR_F64, 1, values_shape, error);
    ski_tensor *vectors_out =
        api->create(SKI_TENSOR_F64, 2, vectors_shape, error);
    if (!values_out || !vectors_out) {
        if (values_out)
            api->release(values_out);
        if (vectors_out)
            api->release(vectors_out);
        return SKI_TENSOR_ERROR;
    }

    double *values_data =
        static_cast<double *>(api->mutable_data(values_out));
    double *vectors_data =
        static_cast<double *>(api->mutable_data(vectors_out));
    if ((!values_data && n != 0) || (!vectors_data && n * n != 0)) {
        api->release(values_out);
        api->release(vectors_out);
        return fail(error, "tensor.op_invalid",
                    "eigh cannot access output data");
    }
    if (n == 0) {
        outputs[0] = values_out;
        outputs[1] = vectors_out;
        return SKI_TENSOR_OK;
    }

    std::vector<double> matrix(n * n);
    const double *input = static_cast<const double *>(source);
    for (std::size_t i = 0; i < n; ++i)
        for (std::size_t j = 0; j < n; ++j)
            matrix[j * n + i] = input[i * n + j];

    char jobz = 'V';
    char uplo = 'L';
    int info = 0;
    int lwork = -1;
    double work_query = 0.0;
    dsyev_(&jobz, &uplo, &n_i, matrix.data(), &n_i, values_data, &work_query,
           &lwork, &info);
    if (info != 0) {
        api->release(values_out);
        api->release(vectors_out);
        return fail(error, "linalg.eigh", "dsyev workspace query failed");
    }
    lwork = std::max(1, static_cast<int>(work_query));
    std::vector<double> work(static_cast<std::size_t>(lwork));
    dsyev_(&jobz, &uplo, &n_i, matrix.data(), &n_i, values_data, work.data(),
           &lwork, &info);
    if (info != 0) {
        api->release(values_out);
        api->release(vectors_out);
        return fail(error, "linalg.eigh", "dsyev failed");
    }

    for (std::size_t i = 0; i < n; ++i)
        for (std::size_t j = 0; j < n; ++j)
            vectors_data[i * n + j] = matrix[j * n + i];

    outputs[0] = values_out;
    outputs[1] = vectors_out;
    return SKI_TENSOR_OK;
}

ski_tensor_status eigh_f32(const ski_tensor_api *api,
                             const ski_tensor *const *inputs,
                             size_t input_count,
                             const ski_tensor_options *options,
                             ski_tensor **outputs, size_t output_count,
                             void *user_data, ski_tensor_error *error) {
    (void)options;
    (void)user_data;
    if (input_count != 1 || output_count != 2)
        return fail(error, "tensor.op_arity",
                    "eigh_f32 expects one input and two outputs");
    if (!inputs || !inputs[0] || !outputs)
        return fail(error, "tensor.op_invalid",
                    "eigh_f32 received a null tensor");

    std::size_t rows = 0, cols = 0;
    const void *source = nullptr;
    if (!matrix_info(api, inputs[0], SKI_TENSOR_F32, &rows, &cols, &source,
                     error))
        return fail(error, "tensor.not_contiguous",
                    "eigh_f32 requires a contiguous rank-2 f32 tensor");
    if (rows != cols)
        return fail(error, "linalg.not_square",
                    "eigh_f32 requires a square matrix");
    if (rows > static_cast<std::size_t>(std::numeric_limits<int>::max()))
        return fail(error, "tensor.overflow",
                    "eigh_f32 dimension exceeds LAPACK limits");

    const std::size_t n = rows;
    const int n_i = static_cast<int>(n);
    const std::int64_t values_shape[1] = {static_cast<std::int64_t>(n)};
    const std::int64_t vectors_shape[2] = {
        static_cast<std::int64_t>(n), static_cast<std::int64_t>(n)};
    ski_tensor *values_out =
        api->create(SKI_TENSOR_F32, 1, values_shape, error);
    ski_tensor *vectors_out =
        api->create(SKI_TENSOR_F32, 2, vectors_shape, error);
    if (!values_out || !vectors_out) {
        api->release(values_out);
        api->release(vectors_out);
        return SKI_TENSOR_ERROR;
    }

    float *values_data =
        static_cast<float *>(api->mutable_data(values_out));
    float *vectors_data =
        static_cast<float *>(api->mutable_data(vectors_out));
    if ((!values_data && n != 0) || (!vectors_data && n * n != 0)) {
        api->release(values_out);
        api->release(vectors_out);
        return fail(error, "tensor.op_invalid",
                    "eigh_f32 cannot access output data");
    }
    if (n == 0) {
        outputs[0] = values_out;
        outputs[1] = vectors_out;
        return SKI_TENSOR_OK;
    }

    std::vector<float> matrix(n * n);
    const float *input = static_cast<const float *>(source);
    for (std::size_t i = 0; i < n; ++i)
        for (std::size_t j = 0; j < n; ++j)
            matrix[j * n + i] = input[i * n + j];

    char jobz = 'V';
    char uplo = 'L';
    int info = 0;
    int lwork = -1;
    float work_query = 0.0f;
    ssyev_(&jobz, &uplo, &n_i, matrix.data(), &n_i, values_data, &work_query,
           &lwork, &info);
    if (info != 0) {
        api->release(values_out);
        api->release(vectors_out);
        return fail(error, "linalg.eigh", "ssyev workspace query failed");
    }
    lwork = std::max(1, static_cast<int>(work_query));
    std::vector<float> work(static_cast<std::size_t>(lwork));
    ssyev_(&jobz, &uplo, &n_i, matrix.data(), &n_i, values_data, work.data(),
           &lwork, &info);
    if (info != 0) {
        api->release(values_out);
        api->release(vectors_out);
        return fail(error, "linalg.eigh", "ssyev failed");
    }

    for (std::size_t i = 0; i < n; ++i)
        for (std::size_t j = 0; j < n; ++j)
            vectors_data[i * n + j] = matrix[j * n + i];

    outputs[0] = values_out;
    outputs[1] = vectors_out;
    return SKI_TENSOR_OK;
}

ski_tensor_status eigvals(const ski_tensor_api *api,
                            const ski_tensor *const *inputs,
                            size_t input_count,
                            const ski_tensor_options *options,
                            ski_tensor **outputs, size_t output_count,
                            void *user_data, ski_tensor_error *error) {
    (void)options;
    (void)user_data;
    if (input_count != 1 || output_count != 2)
        return fail(error, "tensor.op_arity",
                    "eigvals expects one input and two outputs");
    if (!inputs || !inputs[0] || !outputs)
        return fail(error, "tensor.op_invalid",
                    "eigvals received a null tensor");

    std::size_t rows = 0, cols = 0;
    const void *source = nullptr;
    if (!matrix_info(api, inputs[0], SKI_TENSOR_F64, &rows, &cols, &source,
                     error))
        return fail(error, "tensor.not_contiguous",
                    "eigvals requires a contiguous rank-2 f64 tensor");
    if (rows != cols)
        return fail(error, "linalg.not_square",
                    "eigvals requires a square matrix");
    if (rows > static_cast<std::size_t>(std::numeric_limits<int>::max()))
        return fail(error, "tensor.overflow",
                    "eigvals dimension exceeds LAPACK limits");

    const std::size_t n = rows;
    const int n_i = static_cast<int>(n);
    const std::int64_t shape[1] = {static_cast<std::int64_t>(n)};
    ski_tensor *real_out =
        api->create(SKI_TENSOR_F64, 1, shape, error);
    ski_tensor *imag_out =
        api->create(SKI_TENSOR_F64, 1, shape, error);
    if (!real_out || !imag_out) {
        if (real_out)
            api->release(real_out);
        if (imag_out)
            api->release(imag_out);
        return SKI_TENSOR_ERROR;
    }

    double *real_data = static_cast<double *>(api->mutable_data(real_out));
    double *imag_data = static_cast<double *>(api->mutable_data(imag_out));
    if ((!real_data && n != 0) || (!imag_data && n != 0)) {
        api->release(real_out);
        api->release(imag_out);
        return fail(error, "tensor.op_invalid",
                    "eigvals cannot access output data");
    }
    if (n == 0) {
        outputs[0] = real_out;
        outputs[1] = imag_out;
        return SKI_TENSOR_OK;
    }

    std::vector<double> matrix(n * n);
    const double *input = static_cast<const double *>(source);
    for (std::size_t i = 0; i < n; ++i)
        for (std::size_t j = 0; j < n; ++j)
            matrix[j * n + i] = input[i * n + j];

    char jobvl = 'N';
    char jobvr = 'N';
    double dummy = 0.0;
    int ld = 1;
    int info = 0;
    int lwork = -1;
    double work_query = 0.0;
    dgeev_(&jobvl, &jobvr, &n_i, matrix.data(), &n_i, real_data, imag_data,
           &dummy, &ld, &dummy, &ld, &work_query, &lwork, &info);
    if (info != 0) {
        api->release(real_out);
        api->release(imag_out);
        return fail(error, "linalg.eigvals",
                    "dgeev workspace query failed");
    }
    lwork = std::max(1, static_cast<int>(work_query));
    std::vector<double> work(static_cast<std::size_t>(lwork));
    dgeev_(&jobvl, &jobvr, &n_i, matrix.data(), &n_i, real_data, imag_data,
           &dummy, &ld, &dummy, &ld, work.data(), &lwork, &info);
    if (info != 0) {
        api->release(real_out);
        api->release(imag_out);
        return fail(error, "linalg.eigvals", "dgeev failed");
    }

    outputs[0] = real_out;
    outputs[1] = imag_out;
    return SKI_TENSOR_OK;
}

ski_tensor_status eigvals_f32(const ski_tensor_api *api,
                                const ski_tensor *const *inputs,
                                size_t input_count,
                                const ski_tensor_options *options,
                                ski_tensor **outputs, size_t output_count,
                                void *user_data, ski_tensor_error *error) {
    (void)options;
    (void)user_data;
    if (input_count != 1 || output_count != 2)
        return fail(error, "tensor.op_arity",
                    "eigvals_f32 expects one input and two outputs");
    if (!inputs || !inputs[0] || !outputs)
        return fail(error, "tensor.op_invalid",
                    "eigvals_f32 received a null tensor");

    std::size_t rows = 0, cols = 0;
    const void *source = nullptr;
    if (!matrix_info(api, inputs[0], SKI_TENSOR_F32, &rows, &cols, &source,
                     error))
        return fail(error, "tensor.not_contiguous",
                    "eigvals_f32 requires a contiguous rank-2 f32 tensor");
    if (rows != cols)
        return fail(error, "linalg.not_square",
                    "eigvals_f32 requires a square matrix");
    if (rows > static_cast<std::size_t>(std::numeric_limits<int>::max()))
        return fail(error, "tensor.overflow",
                    "eigvals_f32 dimension exceeds LAPACK limits");

    const std::size_t n = rows;
    const int n_i = static_cast<int>(n);
    const std::int64_t shape[1] = {static_cast<std::int64_t>(n)};
    ski_tensor *real_out =
        api->create(SKI_TENSOR_F32, 1, shape, error);
    ski_tensor *imag_out =
        api->create(SKI_TENSOR_F32, 1, shape, error);
    if (!real_out || !imag_out) {
        api->release(real_out);
        api->release(imag_out);
        return SKI_TENSOR_ERROR;
    }

    float *real_data = static_cast<float *>(api->mutable_data(real_out));
    float *imag_data = static_cast<float *>(api->mutable_data(imag_out));
    if ((!real_data && n != 0) || (!imag_data && n != 0)) {
        api->release(real_out);
        api->release(imag_out);
        return fail(error, "tensor.op_invalid",
                    "eigvals_f32 cannot access output data");
    }
    if (n == 0) {
        outputs[0] = real_out;
        outputs[1] = imag_out;
        return SKI_TENSOR_OK;
    }

    std::vector<float> matrix(n * n);
    const float *input = static_cast<const float *>(source);
    for (std::size_t i = 0; i < n; ++i)
        for (std::size_t j = 0; j < n; ++j)
            matrix[j * n + i] = input[i * n + j];

    char jobvl = 'N';
    char jobvr = 'N';
    float dummy = 0.0f;
    int ld = 1;
    int info = 0;
    int lwork = -1;
    float work_query = 0.0f;
    sgeev_(&jobvl, &jobvr, &n_i, matrix.data(), &n_i, real_data, imag_data,
           &dummy, &ld, &dummy, &ld, &work_query, &lwork, &info);
    if (info != 0) {
        api->release(real_out);
        api->release(imag_out);
        return fail(error, "linalg.eigvals",
                    "sgeev workspace query failed");
    }
    lwork = std::max(1, static_cast<int>(work_query));
    std::vector<float> work(static_cast<std::size_t>(lwork));
    sgeev_(&jobvl, &jobvr, &n_i, matrix.data(), &n_i, real_data, imag_data,
           &dummy, &ld, &dummy, &ld, work.data(), &lwork, &info);
    if (info != 0) {
        api->release(real_out);
        api->release(imag_out);
        return fail(error, "linalg.eigvals", "sgeev failed");
    }

    outputs[0] = real_out;
    outputs[1] = imag_out;
    return SKI_TENSOR_OK;
}

ski_tensor_status eig(const ski_tensor_api *api,
                        const ski_tensor *const *inputs,
                        size_t input_count,
                        const ski_tensor_options *options,
                        ski_tensor **outputs, size_t output_count,
                        void *user_data, ski_tensor_error *error) {
    (void)options;
    (void)user_data;
    if (input_count != 1 || output_count != 4)
        return fail(error, "tensor.op_arity",
                    "eig expects one input and four outputs");
    if (!inputs || !inputs[0] || !outputs)
        return fail(error, "tensor.op_invalid",
                    "eig received a null tensor");

    std::size_t rows = 0, cols = 0;
    const void *source = nullptr;
    if (!matrix_info(api, inputs[0], SKI_TENSOR_F64, &rows, &cols, &source,
                     error))
        return fail(error, "tensor.not_contiguous",
                    "eig requires a contiguous rank-2 f64 tensor");
    if (rows != cols)
        return fail(error, "linalg.not_square",
                    "eig requires a square matrix");
    if (rows > static_cast<std::size_t>(std::numeric_limits<int>::max()))
        return fail(error, "tensor.overflow",
                    "eig dimension exceeds LAPACK limits");

    const std::size_t n = rows;
    const int n_i = static_cast<int>(n);
    const std::int64_t vector_shape[1] = {
        static_cast<std::int64_t>(n)};
    const std::int64_t matrix_shape[2] = {
        static_cast<std::int64_t>(n), static_cast<std::int64_t>(n)};
    ski_tensor *real_values =
        api->create(SKI_TENSOR_F64, 1, vector_shape, error);
    ski_tensor *imag_values =
        api->create(SKI_TENSOR_F64, 1, vector_shape, error);
    ski_tensor *real_vectors =
        api->create(SKI_TENSOR_F64, 2, matrix_shape, error);
    ski_tensor *imag_vectors =
        api->create(SKI_TENSOR_F64, 2, matrix_shape, error);
    if (!real_values || !imag_values || !real_vectors || !imag_vectors) {
        if (real_values)
            api->release(real_values);
        if (imag_values)
            api->release(imag_values);
        if (real_vectors)
            api->release(real_vectors);
        if (imag_vectors)
            api->release(imag_vectors);
        return SKI_TENSOR_ERROR;
    }

    double *wr = static_cast<double *>(api->mutable_data(real_values));
    double *wi = static_cast<double *>(api->mutable_data(imag_values));
    double *vectors_real =
        static_cast<double *>(api->mutable_data(real_vectors));
    double *vectors_imag =
        static_cast<double *>(api->mutable_data(imag_vectors));
    if ((!wr && n != 0) || (!wi && n != 0) ||
        (!vectors_real && n * n != 0) ||
        (!vectors_imag && n * n != 0)) {
        api->release(real_values);
        api->release(imag_values);
        api->release(real_vectors);
        api->release(imag_vectors);
        return fail(error, "tensor.op_invalid",
                    "eig cannot access output data");
    }
    if (n == 0) {
        outputs[0] = real_values;
        outputs[1] = imag_values;
        outputs[2] = real_vectors;
        outputs[3] = imag_vectors;
        return SKI_TENSOR_OK;
    }

    std::vector<double> matrix(n * n);
    const double *input = static_cast<const double *>(source);
    for (std::size_t i = 0; i < n; ++i)
        for (std::size_t j = 0; j < n; ++j)
            matrix[j * n + i] = input[i * n + j];

    std::vector<double> vr_column_major(n * n);
    char jobvl = 'N';
    char jobvr = 'V';
    double dummy = 0.0;
    int ld = 1;
    int info = 0;
    int lwork = -1;
    double work_query = 0.0;
    dgeev_(&jobvl, &jobvr, &n_i, matrix.data(), &n_i, wr, wi, &dummy, &ld,
           vr_column_major.data(), &n_i, &work_query, &lwork, &info);
    if (info != 0) {
        api->release(real_values);
        api->release(imag_values);
        api->release(real_vectors);
        api->release(imag_vectors);
        return fail(error, "linalg.eig", "dgeev workspace query failed");
    }
    lwork = std::max(1, static_cast<int>(work_query));
    std::vector<double> work(static_cast<std::size_t>(lwork));
    dgeev_(&jobvl, &jobvr, &n_i, matrix.data(), &n_i, wr, wi, &dummy, &ld,
           vr_column_major.data(), &n_i, work.data(), &lwork, &info);
    if (info != 0) {
        api->release(real_values);
        api->release(imag_values);
        api->release(real_vectors);
        api->release(imag_vectors);
        return fail(error, "linalg.eig", "dgeev failed");
    }

    for (std::size_t j = 0; j < n; ++j) {
        if (wi[j] > 0.0) {
            for (std::size_t i = 0; i < n; ++i) {
                vectors_real[i * n + j] = vr_column_major[j * n + i];
                vectors_imag[i * n + j] =
                    vr_column_major[(j + 1) * n + i];
                vectors_real[i * n + j + 1] =
                    vr_column_major[j * n + i];
                vectors_imag[i * n + j + 1] =
                    -vr_column_major[(j + 1) * n + i];
            }
        } else if (wi[j] == 0.0) {
            for (std::size_t i = 0; i < n; ++i) {
                vectors_real[i * n + j] = vr_column_major[j * n + i];
                vectors_imag[i * n + j] = 0.0;
            }
        }
    }

    outputs[0] = real_values;
    outputs[1] = imag_values;
    outputs[2] = real_vectors;
    outputs[3] = imag_vectors;
    return SKI_TENSOR_OK;
}

ski_tensor_status eig_f32(const ski_tensor_api *api,
                            const ski_tensor *const *inputs,
                            size_t input_count,
                            const ski_tensor_options *options,
                            ski_tensor **outputs, size_t output_count,
                            void *user_data, ski_tensor_error *error) {
    (void)options;
    (void)user_data;
    if (input_count != 1 || output_count != 4)
        return fail(error, "tensor.op_arity",
                    "eig_f32 expects one input and four outputs");
    if (!inputs || !inputs[0] || !outputs)
        return fail(error, "tensor.op_invalid",
                    "eig_f32 received a null tensor");

    std::size_t rows = 0, cols = 0;
    const void *source = nullptr;
    if (!matrix_info(api, inputs[0], SKI_TENSOR_F32, &rows, &cols, &source,
                     error))
        return fail(error, "tensor.not_contiguous",
                    "eig_f32 requires a contiguous rank-2 f32 tensor");
    if (rows != cols)
        return fail(error, "linalg.not_square",
                    "eig_f32 requires a square matrix");
    if (rows > static_cast<std::size_t>(std::numeric_limits<int>::max()))
        return fail(error, "tensor.overflow",
                    "eig_f32 dimension exceeds LAPACK limits");

    const std::size_t n = rows;
    const int n_i = static_cast<int>(n);
    const std::int64_t vector_shape[1] = {
        static_cast<std::int64_t>(n)};
    const std::int64_t matrix_shape[2] = {
        static_cast<std::int64_t>(n), static_cast<std::int64_t>(n)};
    ski_tensor *real_values =
        api->create(SKI_TENSOR_F32, 1, vector_shape, error);
    ski_tensor *imag_values =
        api->create(SKI_TENSOR_F32, 1, vector_shape, error);
    ski_tensor *real_vectors =
        api->create(SKI_TENSOR_F32, 2, matrix_shape, error);
    ski_tensor *imag_vectors =
        api->create(SKI_TENSOR_F32, 2, matrix_shape, error);
    if (!real_values || !imag_values || !real_vectors || !imag_vectors) {
        if (real_values)
            api->release(real_values);
        if (imag_values)
            api->release(imag_values);
        if (real_vectors)
            api->release(real_vectors);
        if (imag_vectors)
            api->release(imag_vectors);
        return SKI_TENSOR_ERROR;
    }

    float *wr = static_cast<float *>(api->mutable_data(real_values));
    float *wi = static_cast<float *>(api->mutable_data(imag_values));
    float *vectors_real =
        static_cast<float *>(api->mutable_data(real_vectors));
    float *vectors_imag =
        static_cast<float *>(api->mutable_data(imag_vectors));
    if ((!wr && n != 0) || (!wi && n != 0) ||
        (!vectors_real && n * n != 0) ||
        (!vectors_imag && n * n != 0)) {
        api->release(real_values);
        api->release(imag_values);
        api->release(real_vectors);
        api->release(imag_vectors);
        return fail(error, "tensor.op_invalid",
                    "eig_f32 cannot access output data");
    }
    if (n == 0) {
        outputs[0] = real_values;
        outputs[1] = imag_values;
        outputs[2] = real_vectors;
        outputs[3] = imag_vectors;
        return SKI_TENSOR_OK;
    }

    std::vector<float> matrix(n * n);
    const float *input = static_cast<const float *>(source);
    for (std::size_t i = 0; i < n; ++i)
        for (std::size_t j = 0; j < n; ++j)
            matrix[j * n + i] = input[i * n + j];

    std::vector<float> vr_column_major(n * n);
    char jobvl = 'N';
    char jobvr = 'V';
    float dummy = 0.0f;
    int ld = 1;
    int info = 0;
    int lwork = -1;
    float work_query = 0.0f;
    sgeev_(&jobvl, &jobvr, &n_i, matrix.data(), &n_i, wr, wi, &dummy, &ld,
           vr_column_major.data(), &n_i, &work_query, &lwork, &info);
    if (info != 0) {
        api->release(real_values);
        api->release(imag_values);
        api->release(real_vectors);
        api->release(imag_vectors);
        return fail(error, "linalg.eig", "sgeev workspace query failed");
    }
    lwork = std::max(1, static_cast<int>(work_query));
    std::vector<float> work(static_cast<std::size_t>(lwork));
    sgeev_(&jobvl, &jobvr, &n_i, matrix.data(), &n_i, wr, wi, &dummy, &ld,
           vr_column_major.data(), &n_i, work.data(), &lwork, &info);
    if (info != 0) {
        api->release(real_values);
        api->release(imag_values);
        api->release(real_vectors);
        api->release(imag_vectors);
        return fail(error, "linalg.eig", "sgeev failed");
    }

    for (std::size_t j = 0; j < n; ++j) {
        if (wi[j] > 0.0f) {
            for (std::size_t i = 0; i < n; ++i) {
                vectors_real[i * n + j] = vr_column_major[j * n + i];
                vectors_imag[i * n + j] =
                    vr_column_major[(j + 1) * n + i];
                vectors_real[i * n + j + 1] =
                    vr_column_major[j * n + i];
                vectors_imag[i * n + j + 1] =
                    -vr_column_major[(j + 1) * n + i];
            }
        } else if (wi[j] == 0.0f) {
            for (std::size_t i = 0; i < n; ++i) {
                vectors_real[i * n + j] = vr_column_major[j * n + i];
                vectors_imag[i * n + j] = 0.0f;
            }
        }
    }

    outputs[0] = real_values;
    outputs[1] = imag_values;
    outputs[2] = real_vectors;
    outputs[3] = imag_vectors;
    return SKI_TENSOR_OK;
}

ski_tensor_status solve(const ski_tensor_api *api,
                          const ski_tensor *const *inputs,
                          size_t input_count,
                          const ski_tensor_options *options,
                          ski_tensor **outputs, size_t output_count,
                          void *user_data, ski_tensor_error *error) {
    (void)options;
    (void)user_data;
    if (input_count != 2 || output_count != 1)
        return fail(error, "tensor.op_arity",
                    "openblas.solve expects two inputs and one output");
    if (!inputs || !inputs[0] || !inputs[1] || !outputs)
        return fail(error, "tensor.op_invalid",
                    "openblas.solve received a null tensor");

    std::size_t n = 0, cols = 0;
    const void *left = nullptr;
    if (!matrix_info(api, inputs[0], SKI_TENSOR_F64, &n, &cols, &left,
                     error) ||
        n != cols)
        return fail(error, "linalg.not_square",
                    "openblas.solve requires a square f64 matrix");
    if (n > static_cast<std::size_t>(std::numeric_limits<int>::max()))
        return fail(error, "tensor.overflow",
                    "openblas.solve dimension exceeds LAPACK limits");

    const std::size_t rhs_rank = api->rank(inputs[1]);
    if (rhs_rank != 1 && rhs_rank != 2)
        return fail(error, "tensor.rank",
                    "openblas.solve expects a rank-1 or rank-2 RHS");
    const std::int64_t *rhs_shape = api->shape(inputs[1]);
    if ((rhs_rank == 1 && rhs_shape[0] != static_cast<std::int64_t>(n)) ||
        (rhs_rank == 2 && rhs_shape[0] != static_cast<std::int64_t>(n)))
        return fail(error, "tensor.shape_mismatch",
                    "openblas.solve RHS row count does not match");
    const std::size_t rhs_cols =
        rhs_rank == 1 ? 1 : static_cast<std::size_t>(rhs_shape[1]);
    if (rhs_cols >
        static_cast<std::size_t>(std::numeric_limits<int>::max()))
        return fail(error, "tensor.overflow",
                    "openblas.solve RHS columns exceed LAPACK limits");

    const std::int64_t *rhs_strides = api->strides(inputs[1]);
    if (!rhs_strides ||
        rhs_strides[rhs_rank - 1] != 1 ||
        (rhs_rank == 2 && rhs_strides[0] != rhs_shape[1]))
        return fail(error, "tensor.not_contiguous",
                    "openblas.solve requires a contiguous RHS");

    const std::int64_t *out_shape = rhs_shape;
    ski_tensor *result =
        api->create(SKI_TENSOR_F64, rhs_rank, out_shape, error);
    if (!result)
        return SKI_TENSOR_ERROR;
    double *out = static_cast<double *>(api->mutable_data(result));
    if (!out && n * rhs_cols != 0) {
        api->release(result);
        return fail(error, "tensor.op_invalid",
                    "openblas.solve cannot access output data");
    }

    std::vector<double> a(n * n);
    const double *a_data = static_cast<const double *>(left);
    for (std::size_t i = 0; i < n; ++i)
        for (std::size_t j = 0; j < n; ++j)
            a[j * n + i] = a_data[i * n + j];

    std::vector<double> b(n * rhs_cols);
    const double *rhs = static_cast<const double *>(api->data(inputs[1]));
    for (std::size_t i = 0; i < n; ++i)
        for (std::size_t j = 0; j < rhs_cols; ++j)
            b[j * n + i] = rhs[i * rhs_cols + j];

    std::vector<int> pivots(n);
    int n_i = static_cast<int>(n);
    int nrhs_i = static_cast<int>(rhs_cols);
    int info = 0;
    dgesv_(&n_i, &nrhs_i, a.data(), &n_i, pivots.data(), b.data(), &n_i,
           &info);
    if (info > 0) {
        api->release(result);
        return fail(error, "linalg.singular", "openblas.solve singular matrix");
    }
    if (info < 0) {
        api->release(result);
        return fail(error, "linalg.solve", "openblas.solve invalid argument");
    }

    for (std::size_t i = 0; i < n; ++i)
        for (std::size_t j = 0; j < rhs_cols; ++j)
            out[i * rhs_cols + j] = b[j * n + i];

    outputs[0] = result;
    return SKI_TENSOR_OK;
}

ski_tensor_status inverse(const ski_tensor_api *api,
                            const ski_tensor *const *inputs,
                            size_t input_count,
                            const ski_tensor_options *options,
                            ski_tensor **outputs, size_t output_count,
                            void *user_data, ski_tensor_error *error) {
    (void)options;
    (void)user_data;
    if (input_count != 1 || output_count != 1)
        return fail(error, "tensor.op_arity",
                    "openblas.inverse expects one input and one output");
    if (!inputs || !inputs[0] || !outputs)
        return fail(error, "tensor.op_invalid",
                    "openblas.inverse received a null tensor");

    std::size_t n = 0, cols = 0;
    const void *source = nullptr;
    if (!matrix_info(api, inputs[0], SKI_TENSOR_F64, &n, &cols, &source,
                     error) ||
        n != cols)
        return fail(error, "linalg.not_square",
                    "openblas.inverse requires a square f64 matrix");
    if (n > static_cast<std::size_t>(std::numeric_limits<int>::max()))
        return fail(error, "tensor.overflow",
                    "openblas.inverse dimension exceeds LAPACK limits");

    const std::int64_t shape[2] = {
        static_cast<std::int64_t>(n), static_cast<std::int64_t>(n)};
    ski_tensor *result =
        api->create(SKI_TENSOR_F64, 2, shape, error);
    if (!result)
        return SKI_TENSOR_ERROR;
    double *out = static_cast<double *>(api->mutable_data(result));
    if (!out && n * n != 0) {
        api->release(result);
        return fail(error, "tensor.op_invalid",
                    "openblas.inverse cannot access output data");
    }

    std::vector<double> a(n * n);
    const double *a_data = static_cast<const double *>(source);
    for (std::size_t i = 0; i < n; ++i)
        for (std::size_t j = 0; j < n; ++j)
            a[j * n + i] = a_data[i * n + j];

    std::vector<double> b(n * n, 0.0);
    for (std::size_t i = 0; i < n; ++i)
        b[i * n + i] = 1.0;

    std::vector<int> pivots(n);
    int n_i = static_cast<int>(n);
    int nrhs_i = n_i;
    int info = 0;
    dgesv_(&n_i, &nrhs_i, a.data(), &n_i, pivots.data(), b.data(), &n_i,
           &info);
    if (info > 0) {
        api->release(result);
        return fail(error, "linalg.singular",
                    "openblas.inverse singular matrix");
    }
    if (info < 0) {
        api->release(result);
        return fail(error, "linalg.inverse",
                    "openblas.inverse invalid argument");
    }

    for (std::size_t i = 0; i < n; ++i)
        for (std::size_t j = 0; j < n; ++j)
            out[i * n + j] = b[j * n + i];

    outputs[0] = result;
    return SKI_TENSOR_OK;
}

ski_tensor_status solve_f32(const ski_tensor_api *api,
                              const ski_tensor *const *inputs,
                              size_t input_count,
                              const ski_tensor_options *options,
                              ski_tensor **outputs, size_t output_count,
                              void *user_data, ski_tensor_error *error) {
    (void)options;
    (void)user_data;
    if (input_count != 2 || output_count != 1)
        return fail(error, "tensor.op_arity",
                    "openblas.solve_f32 expects two inputs and one output");
    if (!inputs || !inputs[0] || !inputs[1] || !outputs)
        return fail(error, "tensor.op_invalid",
                    "openblas.solve_f32 received a null tensor");

    std::size_t n = 0, cols = 0;
    const void *left = nullptr;
    if (!matrix_info(api, inputs[0], SKI_TENSOR_F32, &n, &cols, &left,
                     error) ||
        n != cols)
        return fail(error, "linalg.not_square",
                    "openblas.solve_f32 requires a square f32 matrix");
    if (n > static_cast<std::size_t>(std::numeric_limits<int>::max()))
        return fail(error, "tensor.overflow",
                    "openblas.solve_f32 dimension exceeds LAPACK limits");

    const std::size_t rhs_rank = api->rank(inputs[1]);
    if (rhs_rank != 1 && rhs_rank != 2)
        return fail(error, "tensor.rank",
                    "openblas.solve_f32 expects a rank-1 or rank-2 RHS");
    const std::int64_t *rhs_shape = api->shape(inputs[1]);
    if ((rhs_rank == 1 && rhs_shape[0] != static_cast<std::int64_t>(n)) ||
        (rhs_rank == 2 && rhs_shape[0] != static_cast<std::int64_t>(n)))
        return fail(error, "tensor.shape_mismatch",
                    "openblas.solve_f32 RHS row count does not match");
    const std::size_t rhs_cols =
        rhs_rank == 1 ? 1 : static_cast<std::size_t>(rhs_shape[1]);
    if (rhs_cols >
        static_cast<std::size_t>(std::numeric_limits<int>::max()))
        return fail(error, "tensor.overflow",
                    "openblas.solve_f32 RHS columns exceed LAPACK limits");

    const std::int64_t *rhs_strides = api->strides(inputs[1]);
    if (!rhs_strides || rhs_strides[rhs_rank - 1] != 1 ||
        (rhs_rank == 2 && rhs_strides[0] != rhs_shape[1]))
        return fail(error, "tensor.not_contiguous",
                    "openblas.solve_f32 requires a contiguous RHS");

    ski_tensor *result =
        api->create(SKI_TENSOR_F32, rhs_rank, rhs_shape, error);
    if (!result)
        return SKI_TENSOR_ERROR;
    float *out = static_cast<float *>(api->mutable_data(result));
    if (!out && n * rhs_cols != 0) {
        api->release(result);
        return fail(error, "tensor.op_invalid",
                    "openblas.solve_f32 cannot access output data");
    }

    std::vector<float> a(n * n);
    const float *a_data = static_cast<const float *>(left);
    for (std::size_t i = 0; i < n; ++i)
        for (std::size_t j = 0; j < n; ++j)
            a[j * n + i] = a_data[i * n + j];

    std::vector<float> b(n * rhs_cols);
    const float *rhs = static_cast<const float *>(api->data(inputs[1]));
    for (std::size_t i = 0; i < n; ++i)
        for (std::size_t j = 0; j < rhs_cols; ++j)
            b[j * n + i] = rhs[i * rhs_cols + j];

    std::vector<int> pivots(n);
    int n_i = static_cast<int>(n);
    int nrhs_i = static_cast<int>(rhs_cols);
    int info = 0;
    sgesv_(&n_i, &nrhs_i, a.data(), &n_i, pivots.data(), b.data(), &n_i,
           &info);
    if (info > 0) {
        api->release(result);
        return fail(error, "linalg.singular",
                    "openblas.solve_f32 singular matrix");
    }
    if (info < 0) {
        api->release(result);
        return fail(error, "linalg.solve",
                    "openblas.solve_f32 invalid argument");
    }

    for (std::size_t i = 0; i < n; ++i)
        for (std::size_t j = 0; j < rhs_cols; ++j)
            out[i * rhs_cols + j] = b[j * n + i];

    outputs[0] = result;
    return SKI_TENSOR_OK;
}

ski_tensor_status inverse_f32(const ski_tensor_api *api,
                                const ski_tensor *const *inputs,
                                size_t input_count,
                                const ski_tensor_options *options,
                                ski_tensor **outputs, size_t output_count,
                                void *user_data, ski_tensor_error *error) {
    (void)options;
    (void)user_data;
    if (input_count != 1 || output_count != 1)
        return fail(error, "tensor.op_arity",
                    "openblas.inverse_f32 expects one input and one output");
    if (!inputs || !inputs[0] || !outputs)
        return fail(error, "tensor.op_invalid",
                    "openblas.inverse_f32 received a null tensor");

    std::size_t n = 0, cols = 0;
    const void *source = nullptr;
    if (!matrix_info(api, inputs[0], SKI_TENSOR_F32, &n, &cols, &source,
                     error) ||
        n != cols)
        return fail(error, "linalg.not_square",
                    "openblas.inverse_f32 requires a square f32 matrix");
    if (n > static_cast<std::size_t>(std::numeric_limits<int>::max()))
        return fail(error, "tensor.overflow",
                    "openblas.inverse_f32 dimension exceeds LAPACK limits");

    const std::int64_t shape[2] = {
        static_cast<std::int64_t>(n), static_cast<std::int64_t>(n)};
    ski_tensor *result =
        api->create(SKI_TENSOR_F32, 2, shape, error);
    if (!result)
        return SKI_TENSOR_ERROR;
    float *out = static_cast<float *>(api->mutable_data(result));
    if (!out && n * n != 0) {
        api->release(result);
        return fail(error, "tensor.op_invalid",
                    "openblas.inverse_f32 cannot access output data");
    }

    std::vector<float> a(n * n);
    const float *a_data = static_cast<const float *>(source);
    for (std::size_t i = 0; i < n; ++i)
        for (std::size_t j = 0; j < n; ++j)
            a[j * n + i] = a_data[i * n + j];

    std::vector<float> b(n * n, 0.0f);
    for (std::size_t i = 0; i < n; ++i)
        b[i * n + i] = 1.0f;

    std::vector<int> pivots(n);
    int n_i = static_cast<int>(n);
    int nrhs_i = n_i;
    int info = 0;
    sgesv_(&n_i, &nrhs_i, a.data(), &n_i, pivots.data(), b.data(), &n_i,
           &info);
    if (info > 0) {
        api->release(result);
        return fail(error, "linalg.singular",
                    "openblas.inverse_f32 singular matrix");
    }
    if (info < 0) {
        api->release(result);
        return fail(error, "linalg.inverse",
                    "openblas.inverse_f32 invalid argument");
    }

    for (std::size_t i = 0; i < n; ++i)
        for (std::size_t j = 0; j < n; ++j)
            out[i * n + j] = b[j * n + i];

    outputs[0] = result;
    return SKI_TENSOR_OK;
}

ski_tensor_status det_f64(const ski_tensor_api *api,
                            const ski_tensor *const *inputs,
                            size_t input_count,
                            const ski_tensor_options *options,
                            ski_tensor **outputs, size_t output_count,
                            void *user_data, ski_tensor_error *error) {
    (void)options;
    (void)user_data;
    if (input_count != 1 || output_count != 1)
        return fail(error, "tensor.op_arity",
                    "openblas.det expects one input and one output");
    if (!inputs || !inputs[0] || !outputs)
        return fail(error, "tensor.op_invalid",
                    "openblas.det received a null tensor");

    std::size_t n = 0, cols = 0;
    const void *source = nullptr;
    if (!matrix_info(api, inputs[0], SKI_TENSOR_F64, &n, &cols, &source,
                     error) ||
        n != cols)
        return fail(error, "linalg.not_square",
                    "openblas.det requires a square f64 matrix");
    if (n > static_cast<std::size_t>(std::numeric_limits<int>::max()))
        return fail(error, "tensor.overflow",
                    "openblas.det dimension exceeds LAPACK limits");

    ski_tensor *result = api->create(SKI_TENSOR_F64, 0, nullptr, error);
    if (!result)
        return SKI_TENSOR_ERROR;
    double *out = static_cast<double *>(api->mutable_data(result));
    if (!out) {
        api->release(result);
        return fail(error, "tensor.op_invalid",
                    "openblas.det cannot access output data");
    }

    if (n == 0) {
        *out = 1.0;
        outputs[0] = result;
        return SKI_TENSOR_OK;
    }

    std::vector<double> a(n * n);
    const double *a_data = static_cast<const double *>(source);
    for (std::size_t i = 0; i < n; ++i)
        for (std::size_t j = 0; j < n; ++j)
            a[j * n + i] = a_data[i * n + j];

    std::vector<int> pivots(n);
    int n_i = static_cast<int>(n);
    int info = 0;
    dgetrf_(&n_i, &n_i, a.data(), &n_i, pivots.data(), &info);
    if (info < 0) {
        api->release(result);
        return fail(error, "linalg.det", "openblas.det invalid argument");
    }

    double determinant = info > 0 ? 0.0 : 1.0;
    if (info == 0) {
        for (std::size_t i = 0; i < n; ++i) {
            determinant *= a[i * n + i];
            if (pivots[i] != static_cast<int>(i) + 1)
                determinant = -determinant;
        }
    }
    *out = determinant;
    outputs[0] = result;
    return SKI_TENSOR_OK;
}

ski_tensor_status det_f32(const ski_tensor_api *api,
                            const ski_tensor *const *inputs,
                            size_t input_count,
                            const ski_tensor_options *options,
                            ski_tensor **outputs, size_t output_count,
                            void *user_data, ski_tensor_error *error) {
    (void)options;
    (void)user_data;
    if (input_count != 1 || output_count != 1)
        return fail(error, "tensor.op_arity",
                    "openblas.det_f32 expects one input and one output");
    if (!inputs || !inputs[0] || !outputs)
        return fail(error, "tensor.op_invalid",
                    "openblas.det_f32 received a null tensor");

    std::size_t n = 0, cols = 0;
    const void *source = nullptr;
    if (!matrix_info(api, inputs[0], SKI_TENSOR_F32, &n, &cols, &source,
                     error) ||
        n != cols)
        return fail(error, "linalg.not_square",
                    "openblas.det_f32 requires a square f32 matrix");
    if (n > static_cast<std::size_t>(std::numeric_limits<int>::max()))
        return fail(error, "tensor.overflow",
                    "openblas.det_f32 dimension exceeds LAPACK limits");

    ski_tensor *result = api->create(SKI_TENSOR_F32, 0, nullptr, error);
    if (!result)
        return SKI_TENSOR_ERROR;
    float *out = static_cast<float *>(api->mutable_data(result));
    if (!out) {
        api->release(result);
        return fail(error, "tensor.op_invalid",
                    "openblas.det_f32 cannot access output data");
    }

    if (n == 0) {
        *out = 1.0f;
        outputs[0] = result;
        return SKI_TENSOR_OK;
    }

    std::vector<float> a(n * n);
    const float *a_data = static_cast<const float *>(source);
    for (std::size_t i = 0; i < n; ++i)
        for (std::size_t j = 0; j < n; ++j)
            a[j * n + i] = a_data[i * n + j];

    std::vector<int> pivots(n);
    int n_i = static_cast<int>(n);
    int info = 0;
    sgetrf_(&n_i, &n_i, a.data(), &n_i, pivots.data(), &info);
    if (info < 0) {
        api->release(result);
        return fail(error, "linalg.det", "openblas.det_f32 invalid argument");
    }

    float determinant = info > 0 ? 0.0f : 1.0f;
    if (info == 0) {
        for (std::size_t i = 0; i < n; ++i) {
            determinant *= a[i * n + i];
            if (pivots[i] != static_cast<int>(i) + 1)
                determinant = -determinant;
        }
    }
    *out = determinant;
    outputs[0] = result;
    return SKI_TENSOR_OK;
}

ski_tensor_status cholesky_f64(const ski_tensor_api *api,
                                 const ski_tensor *const *inputs,
                                 size_t input_count,
                                 const ski_tensor_options *options,
                                 ski_tensor **outputs, size_t output_count,
                                 void *user_data, ski_tensor_error *error) {
    (void)options;
    (void)user_data;
    if (input_count != 1 || output_count != 1)
        return fail(error, "tensor.op_arity",
                    "cholesky expects one input and one output");
    if (!inputs || !inputs[0] || !outputs)
        return fail(error, "tensor.op_invalid",
                    "cholesky received a null tensor");

    std::size_t n = 0, cols = 0;
    const void *source = nullptr;
    if (!matrix_info(api, inputs[0], SKI_TENSOR_F64, &n, &cols, &source,
                     error) ||
        n != cols)
        return fail(error, "linalg.not_square",
                    "cholesky requires a square f64 matrix");
    if (n > static_cast<std::size_t>(std::numeric_limits<int>::max()))
        return fail(error, "tensor.overflow",
                    "cholesky dimension exceeds LAPACK limits");

    const std::int64_t shape[2] = {
        static_cast<std::int64_t>(n), static_cast<std::int64_t>(n)};
    ski_tensor *result =
        api->create(SKI_TENSOR_F64, 2, shape, error);
    if (!result)
        return SKI_TENSOR_ERROR;
    double *out = static_cast<double *>(api->mutable_data(result));
    if (!out && n * n != 0) {
        api->release(result);
        return fail(error, "tensor.op_invalid",
                    "cholesky cannot access output data");
    }

    std::vector<double> a(n * n);
    const double *a_data = static_cast<const double *>(source);
    for (std::size_t i = 0; i < n; ++i)
        for (std::size_t j = 0; j < n; ++j)
            a[j * n + i] = a_data[i * n + j];

    char uplo = 'L';
    int n_i = static_cast<int>(n);
    int info = 0;
    dpotrf_(&uplo, &n_i, a.data(), &n_i, &info);
    if (info != 0) {
        api->release(result);
        return fail(error, "linalg.not_positive_definite",
                    "cholesky requires a positive-definite matrix");
    }

    for (std::size_t i = 0; i < n; ++i)
        for (std::size_t j = 0; j < n; ++j)
            out[i * n + j] = j <= i ? a[j * n + i] : 0.0;

    outputs[0] = result;
    return SKI_TENSOR_OK;
}

ski_tensor_status cholesky_f32(const ski_tensor_api *api,
                                 const ski_tensor *const *inputs,
                                 size_t input_count,
                                 const ski_tensor_options *options,
                                 ski_tensor **outputs, size_t output_count,
                                 void *user_data, ski_tensor_error *error) {
    (void)options;
    (void)user_data;
    if (input_count != 1 || output_count != 1)
        return fail(error, "tensor.op_arity",
                    "cholesky_f32 expects one input and one output");
    if (!inputs || !inputs[0] || !outputs)
        return fail(error, "tensor.op_invalid",
                    "cholesky_f32 received a null tensor");

    std::size_t n = 0, cols = 0;
    const void *source = nullptr;
    if (!matrix_info(api, inputs[0], SKI_TENSOR_F32, &n, &cols, &source,
                     error) ||
        n != cols)
        return fail(error, "linalg.not_square",
                    "cholesky_f32 requires a square f32 matrix");
    if (n > static_cast<std::size_t>(std::numeric_limits<int>::max()))
        return fail(error, "tensor.overflow",
                    "cholesky_f32 dimension exceeds LAPACK limits");

    const std::int64_t shape[2] = {
        static_cast<std::int64_t>(n), static_cast<std::int64_t>(n)};
    ski_tensor *result =
        api->create(SKI_TENSOR_F32, 2, shape, error);
    if (!result)
        return SKI_TENSOR_ERROR;
    float *out = static_cast<float *>(api->mutable_data(result));
    if (!out && n * n != 0) {
        api->release(result);
        return fail(error, "tensor.op_invalid",
                    "cholesky_f32 cannot access output data");
    }

    std::vector<float> a(n * n);
    const float *a_data = static_cast<const float *>(source);
    for (std::size_t i = 0; i < n; ++i)
        for (std::size_t j = 0; j < n; ++j)
            a[j * n + i] = a_data[i * n + j];

    char uplo = 'L';
    int n_i = static_cast<int>(n);
    int info = 0;
    spotrf_(&uplo, &n_i, a.data(), &n_i, &info);
    if (info != 0) {
        api->release(result);
        return fail(error, "linalg.not_positive_definite",
                    "cholesky_f32 requires a positive-definite matrix");
    }

    for (std::size_t i = 0; i < n; ++i)
        for (std::size_t j = 0; j < n; ++j)
            out[i * n + j] = j <= i ? a[j * n + i] : 0.0f;

    outputs[0] = result;
    return SKI_TENSOR_OK;
}

ski_tensor_status lstsq_f64(const ski_tensor_api *api,
                              const ski_tensor *const *inputs,
                              size_t input_count,
                              const ski_tensor_options *options,
                              ski_tensor **outputs, size_t output_count,
                              void *user_data, ski_tensor_error *error) {
    (void)options;
    (void)user_data;
    if (input_count != 2 || output_count != 1)
        return fail(error, "tensor.op_arity",
                    "lstsq expects two inputs and one output");
    if (!inputs || !inputs[0] || !inputs[1] || !outputs)
        return fail(error, "tensor.op_invalid",
                    "lstsq received a null tensor");

    std::size_t m = 0, n = 0;
    const void *left = nullptr;
    if (!matrix_info(api, inputs[0], SKI_TENSOR_F64, &m, &n, &left, error))
        return fail(error, "tensor.not_contiguous",
                    "lstsq requires a contiguous rank-2 f64 matrix");
    if (m < n)
        return fail(error, "linalg.shape_mismatch",
                    "lstsq requires rows >= columns");
    if (api->rank(inputs[1]) != 1 ||
        api->shape(inputs[1])[0] != static_cast<std::int64_t>(m))
        return fail(error, "tensor.shape_mismatch",
                    "lstsq RHS length does not match");
    const std::int64_t *rhs_strides = api->strides(inputs[1]);
    if (!rhs_strides || rhs_strides[0] != 1)
        return fail(error, "tensor.not_contiguous",
                    "lstsq requires a contiguous RHS");
    if (m > static_cast<std::size_t>(std::numeric_limits<int>::max()) ||
        n > static_cast<std::size_t>(std::numeric_limits<int>::max()))
        return fail(error, "tensor.overflow",
                    "lstsq dimensions exceed LAPACK limits");

    const std::int64_t shape[1] = {static_cast<std::int64_t>(n)};
    ski_tensor *result =
        api->create(SKI_TENSOR_F64, 1, shape, error);
    if (!result)
        return SKI_TENSOR_ERROR;
    double *out = static_cast<double *>(api->mutable_data(result));
    if (!out && n != 0) {
        api->release(result);
        return fail(error, "tensor.op_invalid",
                    "lstsq cannot access output data");
    }
    if (n == 0) {
        outputs[0] = result;
        return SKI_TENSOR_OK;
    }

    std::vector<double> a(m * n);
    const double *a_data = static_cast<const double *>(left);
    for (std::size_t i = 0; i < m; ++i)
        for (std::size_t j = 0; j < n; ++j)
            a[j * m + i] = a_data[i * n + j];

    std::vector<double> b(m);
    const double *rhs = static_cast<const double *>(api->data(inputs[1]));
    for (std::size_t i = 0; i < m; ++i)
        b[i] = rhs[i];

    char trans = 'N';
    int m_i = static_cast<int>(m);
    int n_i = static_cast<int>(n);
    int nrhs_i = 1;
    int info = 0;
    int lwork = -1;
    double work_query = 0.0;
    dgels_(&trans, &m_i, &n_i, &nrhs_i, a.data(), &m_i, b.data(), &m_i,
           &work_query, &lwork, &info);
    if (info != 0) {
        api->release(result);
        return fail(error, "linalg.lstsq", "dgels workspace query failed");
    }
    lwork = std::max(1, static_cast<int>(work_query));
    std::vector<double> work(static_cast<std::size_t>(lwork));
    dgels_(&trans, &m_i, &n_i, &nrhs_i, a.data(), &m_i, b.data(), &m_i,
           work.data(), &lwork, &info);
    if (info != 0) {
        api->release(result);
        return fail(error, "linalg.lstsq", "dgels failed");
    }

    for (std::size_t i = 0; i < n; ++i)
        out[i] = b[i];

    outputs[0] = result;
    return SKI_TENSOR_OK;
}

ski_tensor_status lstsq_f32(const ski_tensor_api *api,
                              const ski_tensor *const *inputs,
                              size_t input_count,
                              const ski_tensor_options *options,
                              ski_tensor **outputs, size_t output_count,
                              void *user_data, ski_tensor_error *error) {
    (void)options;
    (void)user_data;
    if (input_count != 2 || output_count != 1)
        return fail(error, "tensor.op_arity",
                    "lstsq_f32 expects two inputs and one output");
    if (!inputs || !inputs[0] || !inputs[1] || !outputs)
        return fail(error, "tensor.op_invalid",
                    "lstsq_f32 received a null tensor");

    std::size_t m = 0, n = 0;
    const void *left = nullptr;
    if (!matrix_info(api, inputs[0], SKI_TENSOR_F32, &m, &n, &left, error))
        return fail(error, "tensor.not_contiguous",
                    "lstsq_f32 requires a contiguous rank-2 f32 matrix");
    if (m < n)
        return fail(error, "linalg.shape_mismatch",
                    "lstsq_f32 requires rows >= columns");
    if (api->rank(inputs[1]) != 1 ||
        api->shape(inputs[1])[0] != static_cast<std::int64_t>(m))
        return fail(error, "tensor.shape_mismatch",
                    "lstsq_f32 RHS length does not match");
    const std::int64_t *rhs_strides = api->strides(inputs[1]);
    if (!rhs_strides || rhs_strides[0] != 1)
        return fail(error, "tensor.not_contiguous",
                    "lstsq_f32 requires a contiguous RHS");
    if (m > static_cast<std::size_t>(std::numeric_limits<int>::max()) ||
        n > static_cast<std::size_t>(std::numeric_limits<int>::max()))
        return fail(error, "tensor.overflow",
                    "lstsq_f32 dimensions exceed LAPACK limits");

    const std::int64_t shape[1] = {static_cast<std::int64_t>(n)};
    ski_tensor *result =
        api->create(SKI_TENSOR_F32, 1, shape, error);
    if (!result)
        return SKI_TENSOR_ERROR;
    float *out = static_cast<float *>(api->mutable_data(result));
    if (!out && n != 0) {
        api->release(result);
        return fail(error, "tensor.op_invalid",
                    "lstsq_f32 cannot access output data");
    }
    if (n == 0) {
        outputs[0] = result;
        return SKI_TENSOR_OK;
    }

    std::vector<float> a(m * n);
    const float *a_data = static_cast<const float *>(left);
    for (std::size_t i = 0; i < m; ++i)
        for (std::size_t j = 0; j < n; ++j)
            a[j * m + i] = a_data[i * n + j];

    std::vector<float> b(m);
    const float *rhs = static_cast<const float *>(api->data(inputs[1]));
    for (std::size_t i = 0; i < m; ++i)
        b[i] = rhs[i];

    char trans = 'N';
    int m_i = static_cast<int>(m);
    int n_i = static_cast<int>(n);
    int nrhs_i = 1;
    int info = 0;
    int lwork = -1;
    float work_query = 0.0f;
    sgels_(&trans, &m_i, &n_i, &nrhs_i, a.data(), &m_i, b.data(), &m_i,
           &work_query, &lwork, &info);
    if (info != 0) {
        api->release(result);
        return fail(error, "linalg.lstsq", "sgels workspace query failed");
    }
    lwork = std::max(1, static_cast<int>(work_query));
    std::vector<float> work(static_cast<std::size_t>(lwork));
    sgels_(&trans, &m_i, &n_i, &nrhs_i, a.data(), &m_i, b.data(), &m_i,
           work.data(), &lwork, &info);
    if (info != 0) {
        api->release(result);
        return fail(error, "linalg.lstsq", "sgels failed");
    }

    for (std::size_t i = 0; i < n; ++i)
        out[i] = b[i];

    outputs[0] = result;
    return SKI_TENSOR_OK;
}

template <typename T>
bool complex_pair_info(const ski_tensor_api *api,
                       const ski_tensor *real_tensor,
                       const ski_tensor *imag_tensor, int dtype,
                       std::size_t *rows, std::size_t *cols, const T **real,
                       const T **imag, ski_tensor_error *error) {
    std::size_t rr = 0, rc = 0, ir = 0, ic = 0;
    const void *real_data = nullptr;
    const void *imag_data = nullptr;
    if (!matrix_info(api, real_tensor, dtype, &rr, &rc, &real_data, error) ||
        !matrix_info(api, imag_tensor, dtype, &ir, &ic, &imag_data, error))
        return false;
    if (rr != ir || rc != ic) {
        fail(error, "tensor.shape_mismatch",
             "complex operands must have matching shape");
        return false;
    }
    *rows = rr;
    *cols = rc;
    *real = static_cast<const T *>(real_data);
    *imag = static_cast<const T *>(imag_data);
    return true;
}

template <typename T>
std::vector<std::complex<T>> pack_complex(const T *real, const T *imag,
                                          std::size_t rows,
                                          std::size_t cols) {
    std::vector<std::complex<T>> packed(rows * cols);
    for (std::size_t i = 0; i < rows; ++i)
        for (std::size_t j = 0; j < cols; ++j)
            packed[j * rows + i] =
                std::complex<T>(real[i * cols + j], imag[i * cols + j]);
    return packed;
}

template <typename T>
void unpack_complex(const std::vector<std::complex<T>> &packed,
                    std::size_t rows, std::size_t cols, T *real, T *imag) {
    for (std::size_t i = 0; i < rows; ++i)
        for (std::size_t j = 0; j < cols; ++j) {
            const std::complex<T> value = packed[j * rows + i];
            real[i * cols + j] = value.real();
            imag[i * cols + j] = value.imag();
        }
}

template <typename T>
ski_tensor_status create_complex_outputs(
    const ski_tensor_api *api, int dtype, int rank,
    const std::int64_t *shape, std::size_t count, ski_tensor **out_real,
    ski_tensor **out_imag, T **real, T **imag, ski_tensor_error *error) {
    *out_real = api->create(dtype, rank, shape, error);
    if (!*out_real)
        return SKI_TENSOR_ERROR;
    *out_imag = api->create(dtype, rank, shape, error);
    if (!*out_imag) {
        api->release(*out_real);
        *out_real = nullptr;
        return SKI_TENSOR_ERROR;
    }
    *real = static_cast<T *>(api->mutable_data(*out_real));
    *imag = static_cast<T *>(api->mutable_data(*out_imag));
    if (count != 0 && (!*real || !*imag)) {
        api->release(*out_real);
        api->release(*out_imag);
        *out_real = nullptr;
        *out_imag = nullptr;
        return fail(error, "tensor.op_invalid",
                    "complex output data is unavailable");
    }
    return SKI_TENSOR_OK;
}

template <typename T>
ski_tensor_status complex_solve_impl(
    const ski_tensor_api *api, const ski_tensor *const *inputs,
    size_t input_count, const ski_tensor_options *options,
    ski_tensor **outputs, size_t output_count, int dtype,
    const char *name, ski_tensor_error *error) {
    (void)options;
    if (input_count != 4 || output_count != 2)
        return fail(error, "tensor.op_arity",
                    "complex_solve expects four inputs and two outputs");
    if (!inputs || !outputs || !inputs[0] || !inputs[1] || !inputs[2] ||
        !inputs[3])
        return fail(error, "tensor.op_invalid",
                    "complex_solve received a null tensor");

    std::size_t n = 0, ncols = 0, rhs_rows = 0, rhs_cols = 0;
    const T *ar = nullptr;
    const T *ai = nullptr;
    const T *br = nullptr;
    const T *bi = nullptr;
    if (!complex_pair_info<T>(api, inputs[0], inputs[1], dtype, &n, &ncols,
                              &ar, &ai, error))
        return SKI_TENSOR_ERROR;
    if (n != ncols)
        return fail(error, "linalg.not_square",
                    "complex_solve requires a square matrix");
    if (!complex_pair_info<T>(api, inputs[2], inputs[3], dtype, &rhs_rows,
                              &rhs_cols, &br, &bi, error))
        return SKI_TENSOR_ERROR;
    if (rhs_rows != n)
        return fail(error, "tensor.shape_mismatch",
                    "complex_solve RHS row count does not match");
    if (n > static_cast<std::size_t>(std::numeric_limits<int>::max()) ||
        rhs_cols >
            static_cast<std::size_t>(std::numeric_limits<int>::max()))
        return fail(error, "tensor.overflow",
                    "complex_solve dimension exceeds LAPACK limits");

    const std::int64_t *rhs_shape = api->shape(inputs[2]);
    T *out_real = nullptr;
    T *out_imag = nullptr;
    ski_tensor_status status = create_complex_outputs<T>(
        api, dtype, 2, rhs_shape, n * rhs_cols, &outputs[0], &outputs[1],
        &out_real, &out_imag, error);
    if (status != SKI_TENSOR_OK)
        return status;

    std::vector<std::complex<T>> a = pack_complex(ar, ai, n, n);
    std::vector<std::complex<T>> b = pack_complex(br, bi, n, rhs_cols);
    std::vector<int> pivots(n);
    int n_i = static_cast<int>(n);
    int nrhs_i = static_cast<int>(rhs_cols);
    int info = 0;
    if constexpr (std::is_same_v<T, double>) {
        (void)name;
        zgesv_(&n_i, &nrhs_i, a.data(), &n_i, pivots.data(), b.data(), &n_i,
               &info);
    } else {
        (void)name;
        cgesv_(&n_i, &nrhs_i, a.data(), &n_i, pivots.data(), b.data(), &n_i,
               &info);
    }
    if (info > 0) {
        api->release(outputs[0]);
        api->release(outputs[1]);
        outputs[0] = outputs[1] = nullptr;
        return fail(error, "linalg.singular", "complex_solve singular matrix");
    }
    if (info < 0) {
        api->release(outputs[0]);
        api->release(outputs[1]);
        outputs[0] = outputs[1] = nullptr;
        return fail(error, "linalg.solve", "complex_solve invalid argument");
    }
    unpack_complex(b, n, rhs_cols, out_real, out_imag);
    return SKI_TENSOR_OK;
}

template <typename T>
ski_tensor_status complex_inverse_impl(
    const ski_tensor_api *api, const ski_tensor *const *inputs,
    size_t input_count, const ski_tensor_options *options,
    ski_tensor **outputs, size_t output_count, int dtype,
    const char *name, ski_tensor_error *error) {
    (void)options;
    if (input_count != 2 || output_count != 2)
        return fail(error, "tensor.op_arity",
                    "complex_inverse expects two inputs and two outputs");
    if (!inputs || !outputs || !inputs[0] || !inputs[1])
        return fail(error, "tensor.op_invalid",
                    "complex_inverse received a null tensor");

    std::size_t n = 0, cols = 0;
    const T *ar = nullptr;
    const T *ai = nullptr;
    if (!complex_pair_info<T>(api, inputs[0], inputs[1], dtype, &n, &cols, &ar,
                              &ai, error))
        return SKI_TENSOR_ERROR;
    if (n != cols)
        return fail(error, "linalg.not_square",
                    "complex_inverse requires a square matrix");
    if (n > static_cast<std::size_t>(std::numeric_limits<int>::max()))
        return fail(error, "tensor.overflow",
                    "complex_inverse dimension exceeds LAPACK limits");

    const std::int64_t shape[2] = {static_cast<std::int64_t>(n),
                                   static_cast<std::int64_t>(n)};
    T *out_real = nullptr;
    T *out_imag = nullptr;
    ski_tensor_status status = create_complex_outputs<T>(
        api, dtype, 2, shape, n * n, &outputs[0], &outputs[1], &out_real,
        &out_imag, error);
    if (status != SKI_TENSOR_OK)
        return status;

    std::vector<std::complex<T>> a = pack_complex(ar, ai, n, n);
    std::vector<std::complex<T>> b(n * n, std::complex<T>(0, 0));
    for (std::size_t i = 0; i < n; ++i)
        b[i * n + i] = std::complex<T>(1, 0);
    std::vector<int> pivots(n);
    int n_i = static_cast<int>(n);
    int nrhs_i = n_i;
    int info = 0;
    if constexpr (std::is_same_v<T, double>) {
        (void)name;
        zgesv_(&n_i, &nrhs_i, a.data(), &n_i, pivots.data(), b.data(), &n_i,
               &info);
    } else {
        (void)name;
        cgesv_(&n_i, &nrhs_i, a.data(), &n_i, pivots.data(), b.data(), &n_i,
               &info);
    }
    if (info > 0) {
        api->release(outputs[0]);
        api->release(outputs[1]);
        outputs[0] = outputs[1] = nullptr;
        return fail(error, "linalg.singular",
                    "complex_inverse singular matrix");
    }
    if (info < 0) {
        api->release(outputs[0]);
        api->release(outputs[1]);
        outputs[0] = outputs[1] = nullptr;
        return fail(error, "linalg.inverse",
                    "complex_inverse invalid argument");
    }
    unpack_complex(b, n, n, out_real, out_imag);
    return SKI_TENSOR_OK;
}

template <typename T>
ski_tensor_status complex_det_impl(
    const ski_tensor_api *api, const ski_tensor *const *inputs,
    size_t input_count, const ski_tensor_options *options,
    ski_tensor **outputs, size_t output_count, int dtype,
    const char *name, ski_tensor_error *error) {
    (void)options;
    if (input_count != 2 || output_count != 2)
        return fail(error, "tensor.op_arity",
                    "complex_det expects two inputs and two outputs");
    if (!inputs || !outputs || !inputs[0] || !inputs[1])
        return fail(error, "tensor.op_invalid",
                    "complex_det received a null tensor");

    std::size_t n = 0, cols = 0;
    const T *ar = nullptr;
    const T *ai = nullptr;
    if (!complex_pair_info<T>(api, inputs[0], inputs[1], dtype, &n, &cols, &ar,
                              &ai, error))
        return SKI_TENSOR_ERROR;
    if (n != cols)
        return fail(error, "linalg.not_square",
                    "complex_det requires a square matrix");
    if (n > static_cast<std::size_t>(std::numeric_limits<int>::max()))
        return fail(error, "tensor.overflow",
                    "complex_det dimension exceeds LAPACK limits");

    const std::int64_t shape[1] = {1};
    T *out_real = nullptr;
    T *out_imag = nullptr;
    ski_tensor_status status = create_complex_outputs<T>(
        api, dtype, 1, shape, 1, &outputs[0], &outputs[1], &out_real,
        &out_imag, error);
    if (status != SKI_TENSOR_OK)
        return status;

    if (n == 0) {
        out_real[0] = static_cast<T>(1);
        out_imag[0] = static_cast<T>(0);
        return SKI_TENSOR_OK;
    }

    std::vector<std::complex<T>> a = pack_complex(ar, ai, n, n);
    std::vector<int> pivots(n);
    int n_i = static_cast<int>(n);
    int info = 0;
    if constexpr (std::is_same_v<T, double>) {
        (void)name;
        zgetrf_(&n_i, &n_i, a.data(), &n_i, pivots.data(), &info);
    } else {
        (void)name;
        cgetrf_(&n_i, &n_i, a.data(), &n_i, pivots.data(), &info);
    }
    if (info < 0) {
        api->release(outputs[0]);
        api->release(outputs[1]);
        outputs[0] = outputs[1] = nullptr;
        return fail(error, "linalg.det", "complex_det invalid argument");
    }

    std::complex<T> determinant =
        info > 0 ? std::complex<T>(0, 0) : std::complex<T>(1, 0);
    if (info == 0) {
        for (std::size_t i = 0; i < n; ++i) {
            determinant *= a[i * n + i];
            if (pivots[i] != static_cast<int>(i) + 1)
                determinant = -determinant;
        }
    }
    out_real[0] = determinant.real();
    out_imag[0] = determinant.imag();
    return SKI_TENSOR_OK;
}

template <typename T>
ski_tensor_status complex_eig_impl(
    const ski_tensor_api *api, const ski_tensor *const *inputs,
    size_t input_count, const ski_tensor_options *options,
    ski_tensor **outputs, size_t output_count, int dtype,
    const char *name, ski_tensor_error *error) {
    (void)options;
    if (input_count != 2 || output_count != 4)
        return fail(error, "tensor.op_arity",
                    "complex_eig expects two inputs and four outputs");
    if (!inputs || !outputs || !inputs[0] || !inputs[1])
        return fail(error, "tensor.op_invalid",
                    "complex_eig received a null tensor");

    std::size_t n = 0, cols = 0;
    const T *ar = nullptr;
    const T *ai = nullptr;
    if (!complex_pair_info<T>(api, inputs[0], inputs[1], dtype, &n, &cols, &ar,
                              &ai, error))
        return SKI_TENSOR_ERROR;
    if (n != cols)
        return fail(error, "linalg.not_square",
                    "complex_eig requires a square matrix");
    if (n > static_cast<std::size_t>(std::numeric_limits<int>::max()))
        return fail(error, "tensor.overflow",
                    "complex_eig dimension exceeds LAPACK limits");

    const std::int64_t vec_shape[1] = {static_cast<std::int64_t>(n)};
    const std::int64_t mat_shape[2] = {static_cast<std::int64_t>(n),
                                       static_cast<std::int64_t>(n)};
    T *value_real = nullptr;
    T *value_imag = nullptr;
    T *vector_real = nullptr;
    T *vector_imag = nullptr;
    ski_tensor_status status = create_complex_outputs<T>(
        api, dtype, 1, vec_shape, n, &outputs[0], &outputs[1], &value_real,
        &value_imag, error);
    if (status != SKI_TENSOR_OK)
        return status;
    status = create_complex_outputs<T>(
        api, dtype, 2, mat_shape, n * n, &outputs[2], &outputs[3],
        &vector_real, &vector_imag, error);
    if (status != SKI_TENSOR_OK) {
        api->release(outputs[0]);
        api->release(outputs[1]);
        outputs[0] = outputs[1] = nullptr;
        return status;
    }

    if (n == 0)
        return SKI_TENSOR_OK;

    std::vector<std::complex<T>> a = pack_complex(ar, ai, n, n);
    std::vector<std::complex<T>> values(n);
    std::vector<std::complex<T>> vectors(n * n);
    std::vector<std::complex<T>> vl(1);
    std::vector<T> rwork(2 * n > 0 ? 2 * n : 1);
    std::complex<T> work_query;
    int n_i = static_cast<int>(n);
    int one = 1;
    int lwork = -1;
    int info = 0;
    char jobvl = 'N';
    char jobvr = 'V';
    if constexpr (std::is_same_v<T, double>) {
        (void)name;
        zgeev_(&jobvl, &jobvr, &n_i, a.data(), &n_i, values.data(),
               vl.data(), &one, vectors.data(), &n_i, &work_query, &lwork,
               rwork.data(), &info);
    } else {
        (void)name;
        cgeev_(&jobvl, &jobvr, &n_i, a.data(), &n_i, values.data(),
               vl.data(), &one, vectors.data(), &n_i, &work_query, &lwork,
               rwork.data(), &info);
    }
    if (info != 0) {
        api->release(outputs[0]);
        api->release(outputs[1]);
        api->release(outputs[2]);
        api->release(outputs[3]);
        outputs[0] = outputs[1] = outputs[2] = outputs[3] = nullptr;
        return fail(error, "linalg.convergence",
                    "complex_eig workspace query failed");
    }
    lwork = std::max(1, static_cast<int>(work_query.real()));
    std::vector<std::complex<T>> work(static_cast<std::size_t>(lwork));
    if constexpr (std::is_same_v<T, double>) {
        zgeev_(&jobvl, &jobvr, &n_i, a.data(), &n_i, values.data(),
               vl.data(), &one, vectors.data(), &n_i, work.data(), &lwork,
               rwork.data(), &info);
    } else {
        cgeev_(&jobvl, &jobvr, &n_i, a.data(), &n_i, values.data(),
               vl.data(), &one, vectors.data(), &n_i, work.data(), &lwork,
               rwork.data(), &info);
    }
    if (info > 0) {
        api->release(outputs[0]);
        api->release(outputs[1]);
        api->release(outputs[2]);
        api->release(outputs[3]);
        outputs[0] = outputs[1] = outputs[2] = outputs[3] = nullptr;
        return fail(error, "linalg.convergence", "complex_eig did not converge");
    }
    if (info < 0) {
        api->release(outputs[0]);
        api->release(outputs[1]);
        api->release(outputs[2]);
        api->release(outputs[3]);
        outputs[0] = outputs[1] = outputs[2] = outputs[3] = nullptr;
        return fail(error, "linalg.eig", "complex_eig invalid argument");
    }
    for (std::size_t i = 0; i < n; ++i) {
        value_real[i] = values[i].real();
        value_imag[i] = values[i].imag();
    }
    unpack_complex(vectors, n, n, vector_real, vector_imag);
    return SKI_TENSOR_OK;
}

template <typename T>
ski_tensor_status complex_eigvals_impl(
    const ski_tensor_api *api, const ski_tensor *const *inputs,
    size_t input_count, const ski_tensor_options *options,
    ski_tensor **outputs, size_t output_count, int dtype,
    const char *name, ski_tensor_error *error) {
    (void)options;
    if (input_count != 2 || output_count != 2)
        return fail(error, "tensor.op_arity",
                    "complex_eigvals expects two inputs and two outputs");
    if (!inputs || !outputs || !inputs[0] || !inputs[1])
        return fail(error, "tensor.op_invalid",
                    "complex_eigvals received a null tensor");

    std::size_t n = 0, cols = 0;
    const T *ar = nullptr;
    const T *ai = nullptr;
    if (!complex_pair_info<T>(api, inputs[0], inputs[1], dtype, &n, &cols, &ar,
                              &ai, error))
        return SKI_TENSOR_ERROR;
    if (n != cols)
        return fail(error, "linalg.not_square",
                    "complex_eigvals requires a square matrix");
    if (n > static_cast<std::size_t>(std::numeric_limits<int>::max()))
        return fail(error, "tensor.overflow",
                    "complex_eigvals dimension exceeds LAPACK limits");

    const std::int64_t shape[1] = {static_cast<std::int64_t>(n)};
    T *out_real = nullptr;
    T *out_imag = nullptr;
    ski_tensor_status status = create_complex_outputs<T>(
        api, dtype, 1, shape, n, &outputs[0], &outputs[1], &out_real,
        &out_imag, error);
    if (status != SKI_TENSOR_OK)
        return status;

    if (n == 0)
        return SKI_TENSOR_OK;

    std::vector<std::complex<T>> a = pack_complex(ar, ai, n, n);
    std::vector<std::complex<T>> values(n);
    std::vector<std::complex<T>> vl(1);
    std::vector<std::complex<T>> vr(1);
    std::vector<T> rwork(2 * n > 0 ? 2 * n : 1);
    std::complex<T> work_query;
    int n_i = static_cast<int>(n);
    int one = 1;
    int lwork = -1;
    int info = 0;
    char jobvl = 'N';
    char jobvr = 'N';
    if constexpr (std::is_same_v<T, double>) {
        (void)name;
        zgeev_(&jobvl, &jobvr, &n_i, a.data(), &n_i, values.data(),
               vl.data(), &one, vr.data(), &one, &work_query, &lwork,
               rwork.data(), &info);
    } else {
        (void)name;
        cgeev_(&jobvl, &jobvr, &n_i, a.data(), &n_i, values.data(),
               vl.data(), &one, vr.data(), &one, &work_query, &lwork,
               rwork.data(), &info);
    }
    if (info != 0) {
        api->release(outputs[0]);
        api->release(outputs[1]);
        outputs[0] = outputs[1] = nullptr;
        return fail(error, "linalg.convergence",
                    "complex_eigvals workspace query failed");
    }
    lwork = std::max(1, static_cast<int>(work_query.real()));
    std::vector<std::complex<T>> work(static_cast<std::size_t>(lwork));
    if constexpr (std::is_same_v<T, double>) {
        zgeev_(&jobvl, &jobvr, &n_i, a.data(), &n_i, values.data(),
               vl.data(), &one, vr.data(), &one, work.data(), &lwork,
               rwork.data(), &info);
    } else {
        cgeev_(&jobvl, &jobvr, &n_i, a.data(), &n_i, values.data(),
               vl.data(), &one, vr.data(), &one, work.data(), &lwork,
               rwork.data(), &info);
    }
    if (info > 0) {
        api->release(outputs[0]);
        api->release(outputs[1]);
        outputs[0] = outputs[1] = nullptr;
        return fail(error, "linalg.convergence",
                    "complex_eigvals did not converge");
    }
    if (info < 0) {
        api->release(outputs[0]);
        api->release(outputs[1]);
        outputs[0] = outputs[1] = nullptr;
        return fail(error, "linalg.eig", "complex_eigvals invalid argument");
    }
    for (std::size_t i = 0; i < n; ++i) {
        out_real[i] = values[i].real();
        out_imag[i] = values[i].imag();
    }
    return SKI_TENSOR_OK;
}

#define SKI_COMPLEX_OP(NAME, TYPE, DTYPE, IMPL, IN, OUT)                 \
    ski_tensor_status NAME(const ski_tensor_api *api,                  \
                             const ski_tensor *const *inputs,            \
                             size_t input_count,                           \
                             const ski_tensor_options *options,          \
                             ski_tensor **outputs, size_t output_count,  \
                             void *user_data, ski_tensor_error *error) { \
        (void)user_data;                                                   \
        return IMPL<TYPE>(api, inputs, input_count, options, outputs,      \
                          output_count, DTYPE, #NAME, error);              \
    }

SKI_COMPLEX_OP(complex_solve, double, SKI_TENSOR_F64, complex_solve_impl,
                 4, 2)
SKI_COMPLEX_OP(complex_solve_f32, float, SKI_TENSOR_F32,
                 complex_solve_impl, 4, 2)
SKI_COMPLEX_OP(complex_inverse, double, SKI_TENSOR_F64,
                 complex_inverse_impl, 2, 2)
SKI_COMPLEX_OP(complex_inverse_f32, float, SKI_TENSOR_F32,
                 complex_inverse_impl, 2, 2)
SKI_COMPLEX_OP(complex_det, double, SKI_TENSOR_F64, complex_det_impl, 2,
                 2)
SKI_COMPLEX_OP(complex_det_f32, float, SKI_TENSOR_F32, complex_det_impl,
                 2, 2)
SKI_COMPLEX_OP(complex_eig, double, SKI_TENSOR_F64, complex_eig_impl, 2,
                 4)
SKI_COMPLEX_OP(complex_eig_f32, float, SKI_TENSOR_F32, complex_eig_impl,
                 2, 4)
SKI_COMPLEX_OP(complex_eigvals, double, SKI_TENSOR_F64,
                 complex_eigvals_impl, 2, 2)
SKI_COMPLEX_OP(complex_eigvals_f32, float, SKI_TENSOR_F32,
                 complex_eigvals_impl, 2, 2)

#undef SKI_COMPLEX_OP

const ski_tensor_op g_ops[] = {
    {"openblas.matmul", 1, SKI_TENSOR_OP_DETERMINISTIC, 2, 1, matmul_f64,
     nullptr},
    {"openblas.matmul_f32", 1, SKI_TENSOR_OP_DETERMINISTIC, 2, 1,
     matmul_f32, nullptr},
    {"qr", 1, SKI_TENSOR_OP_DETERMINISTIC, 1, 2, qr, nullptr},
    {"svd", 1, SKI_TENSOR_OP_DETERMINISTIC, 1, 3, svd, nullptr},
    {"eigh", 1, SKI_TENSOR_OP_DETERMINISTIC, 1, 2, eigh, nullptr},
    {"eigvals", 1, SKI_TENSOR_OP_DETERMINISTIC, 1, 2, eigvals, nullptr},
    {"qr_f32", 1, SKI_TENSOR_OP_DETERMINISTIC, 1, 2, qr_f32, nullptr},
    {"svd_f32", 1, SKI_TENSOR_OP_DETERMINISTIC, 1, 3, svd_f32, nullptr},
    {"eigh_f32", 1, SKI_TENSOR_OP_DETERMINISTIC, 1, 2, eigh_f32, nullptr},
    {"eigvals_f32", 1, SKI_TENSOR_OP_DETERMINISTIC, 1, 2, eigvals_f32,
     nullptr},
    {"eig", 1, SKI_TENSOR_OP_DETERMINISTIC, 1, 4, eig, nullptr},
    {"eig_f32", 1, SKI_TENSOR_OP_DETERMINISTIC, 1, 4, eig_f32, nullptr},
    {"openblas.solve", 1, SKI_TENSOR_OP_DETERMINISTIC, 2, 1, solve,
     nullptr},
    {"openblas.inverse", 1, SKI_TENSOR_OP_DETERMINISTIC, 1, 1, inverse,
     nullptr},
    {"openblas.solve_f32", 1, SKI_TENSOR_OP_DETERMINISTIC, 2, 1,
     solve_f32, nullptr},
    {"openblas.inverse_f32", 1, SKI_TENSOR_OP_DETERMINISTIC, 1, 1,
     inverse_f32, nullptr},
    {"openblas.det", 1, SKI_TENSOR_OP_DETERMINISTIC, 1, 1, det_f64,
     nullptr},
    {"openblas.det_f32", 1, SKI_TENSOR_OP_DETERMINISTIC, 1, 1, det_f32,
     nullptr},
    {"cholesky", 1, SKI_TENSOR_OP_DETERMINISTIC, 1, 1, cholesky_f64,
     nullptr},
    {"cholesky_f32", 1, SKI_TENSOR_OP_DETERMINISTIC, 1, 1, cholesky_f32,
     nullptr},
    {"lstsq", 1, SKI_TENSOR_OP_DETERMINISTIC, 2, 1, lstsq_f64, nullptr},
    {"lstsq_f32", 1, SKI_TENSOR_OP_DETERMINISTIC, 2, 1, lstsq_f32,
     nullptr},
    {"complex_solve", 1, SKI_TENSOR_OP_DETERMINISTIC, 4, 2, complex_solve,
     nullptr},
    {"complex_solve_f32", 1, SKI_TENSOR_OP_DETERMINISTIC, 4, 2,
     complex_solve_f32, nullptr},
    {"complex_inverse", 1, SKI_TENSOR_OP_DETERMINISTIC, 2, 2,
     complex_inverse, nullptr},
    {"complex_inverse_f32", 1, SKI_TENSOR_OP_DETERMINISTIC, 2, 2,
     complex_inverse_f32, nullptr},
    {"complex_det", 1, SKI_TENSOR_OP_DETERMINISTIC, 2, 2, complex_det,
     nullptr},
    {"complex_det_f32", 1, SKI_TENSOR_OP_DETERMINISTIC, 2, 2,
     complex_det_f32, nullptr},
    {"complex_eig", 1, SKI_TENSOR_OP_DETERMINISTIC, 2, 4, complex_eig,
     nullptr},
    {"complex_eig_f32", 1, SKI_TENSOR_OP_DETERMINISTIC, 2, 4,
     complex_eig_f32, nullptr},
    {"complex_eigvals", 1, SKI_TENSOR_OP_DETERMINISTIC, 2, 2,
     complex_eigvals, nullptr},
    {"complex_eigvals_f32", 1, SKI_TENSOR_OP_DETERMINISTIC, 2, 2,
     complex_eigvals_f32, nullptr},
};

ski_tensor_status plugin_init(const ski_tensor_api *api,
                                ski_tensor_error *error) {
    if (!api || api->abi_version != SKI_TENSOR_PLUGIN_ABI_VERSION)
        return fail(error, "tensor.abi_mismatch",
                    "OpenBLAS plugin requires tensor ABI v1");
    return SKI_TENSOR_OK;
}

void plugin_fini() {}

const ski_tensor_plugin g_plugin = {
    SKI_TENSOR_PLUGIN_ABI_VERSION,
    sizeof(ski_tensor_plugin),
    "openblas.test",
    g_ops,
    sizeof(g_ops) / sizeof(g_ops[0]),
    plugin_init,
    plugin_fini,
};

} // namespace

extern "C" SKI_TENSOR_PLUGIN_EXPORT const ski_tensor_plugin *
ski_tensor_plugin_descriptor(void) {
    return &g_plugin;
}
