#include "builtins_internal.h"
#include "builtins_tensor_internal.h"

#include "tensor_linalg.h"
#include "tensor_op.h"

#include <string>
#include <utility>
#include <vector>
#include "control_runtime.h"

namespace {

struct value_t *raise_linalg_error(const tensor_error &error) {
    if (runtime_interrupted())
        return NULL;
    eval_raise(newerrorval(error.failed() ? error.kind : "linalg.error",
                           error.failed() ? error.message
                                          : "linear algebra operation failed"));
    return NULL;
}

struct tensor_value_t *require_tensor(struct value_t *value,
                                      const char *operation) {
    if (value && value->type == T_tensor)
        return (struct tensor_value_t *)value;
    yyerror("%s expects a tensor, got %s", operation, typename_of(value));
    return NULL;
}

} // namespace

struct value_t *call_linalg_builtin(
    int functype, const std::vector<struct value_t *> &args) {
    switch (functype) {
        case B_linalg_det: {
            if (args.size() != 1) {
                yyerror("std._linalg.det expects 1 argument, got %d",
                        (int)args.size());
                return NULL;
            }
            struct tensor_value_t *value =
                require_tensor(args[0], "std._linalg.det");
            if (!value)
                return NULL;
            const tensor_storage_ptr &storage = value->value.read();
            if (!storage) {
                tensor_error error;
                error.set("tensor.shape", "cannot compute det of an empty tensor");
                return raise_linalg_error(error);
            }
            tensor_bound_op_ptr backend = tensor_op_backend_get(
                "det", tensor_dtype_name(storage->dtype));
            if (backend) {
                std::vector<tensor_storage_ptr> inputs{storage};
                std::vector<tensor_storage_ptr> outputs;
                tensor_op_options options;
                tensor_error error;
                if (!tensor_op_call_bound(backend, inputs, options, &outputs,
                                          &error))
                    return raise_linalg_error(error);
                if (outputs.size() != 1 || !outputs[0]) {
                    error.set("tensor.op_invalid",
                              "det backend must return one tensor");
                    return raise_linalg_error(error);
                }
                return newfloatval(tensor_read_double(*outputs[0], 0));
            }
            tensor_error error;
            tensor_lu factor;
            if (!tensor_lu_factor(storage, &factor, &error))
                return raise_linalg_error(error);
            double determinant = 0.0;
            if (!tensor_lu_det(factor, &determinant, &error))
                return raise_linalg_error(error);
            return newfloatval(determinant);
        }
        case B_linalg_solve: {
            if (args.size() != 2) {
                yyerror("std._linalg.solve expects 2 arguments, got %d",
                        (int)args.size());
                return NULL;
            }
            struct tensor_value_t *left =
                require_tensor(args[0], "std._linalg.solve");
            struct tensor_value_t *right =
                require_tensor(args[1], "std._linalg.solve");
            if (!left || !right)
                return NULL;
            const tensor_storage_ptr &left_storage = left->value.read();
            const tensor_storage_ptr &right_storage = right->value.read();
            if (!left_storage || !right_storage) {
                tensor_error error;
                error.set("tensor.shape", "cannot solve an empty tensor");
                return raise_linalg_error(error);
            }
            tensor_bound_op_ptr backend = tensor_op_backend_get(
                "solve", tensor_dtype_name(left_storage->dtype));
            if (backend) {
                std::vector<tensor_storage_ptr> inputs{left_storage,
                                                       right_storage};
                std::vector<tensor_storage_ptr> outputs;
                tensor_op_options options;
                tensor_error error;
                if (!tensor_op_call_bound(backend, inputs, options, &outputs,
                                          &error))
                    return raise_linalg_error(error);
                if (outputs.size() != 1) {
                    error.set("tensor.op_invalid",
                              "solve backend must return one tensor");
                    return raise_linalg_error(error);
                }
                return newtensorval(std::move(outputs[0]));
            }
            tensor_error error;
            tensor_lu factor;
            if (!tensor_lu_factor(left_storage, &factor, &error))
                return raise_linalg_error(error);
            tensor_storage_ptr result;
            if (!tensor_lu_solve(factor, right_storage, &result, &error))
                return raise_linalg_error(error);
            return newtensorval(std::move(result));
        }
        case B_linalg_inverse: {
            if (args.size() != 1) {
                yyerror("std._linalg.inverse expects 1 argument, got %d",
                        (int)args.size());
                return NULL;
            }
            struct tensor_value_t *value =
                require_tensor(args[0], "std._linalg.inverse");
            if (!value)
                return NULL;
            const tensor_storage_ptr &storage = value->value.read();
            if (!storage) {
                tensor_error error;
                error.set("tensor.shape", "cannot invert an empty tensor");
                return raise_linalg_error(error);
            }
            tensor_bound_op_ptr backend = tensor_op_backend_get(
                "inverse", tensor_dtype_name(storage->dtype));
            if (backend) {
                std::vector<tensor_storage_ptr> inputs{storage};
                std::vector<tensor_storage_ptr> outputs;
                tensor_op_options options;
                tensor_error error;
                if (!tensor_op_call_bound(backend, inputs, options, &outputs,
                                          &error))
                    return raise_linalg_error(error);
                if (outputs.size() != 1) {
                    error.set("tensor.op_invalid",
                              "inverse backend must return one tensor");
                    return raise_linalg_error(error);
                }
                return newtensorval(std::move(outputs[0]));
            }
            tensor_error error;
            tensor_lu factor;
            if (!tensor_lu_factor(storage, &factor, &error))
                return raise_linalg_error(error);
            tensor_storage_ptr result;
            if (!tensor_lu_inverse(factor, &result, &error))
                return raise_linalg_error(error);
            return newtensorval(std::move(result));
        }
        case B_linalg_qr: {
            if (args.size() != 1) {
                yyerror("std._linalg.qr expects 1 argument, got %d",
                        (int)args.size());
                return NULL;
            }
            struct tensor_value_t *value =
                require_tensor(args[0], "std._linalg.qr");
            if (!value)
                return NULL;
            tensor_storage_ptr q;
            tensor_storage_ptr r;
            tensor_error error;
            if (!tensor_qr(value->value.read(), &q, &r, &error))
                return raise_linalg_error(error);
            struct list_value_t *out = newlistval();
            out->payload->items.push_back(newtensorval(std::move(q)));
            out->payload->items.push_back(newtensorval(std::move(r)));
            return (struct value_t *)out;
        }
        case B_linalg_svd: {
            if (args.size() != 1) {
                yyerror("std._linalg.svd expects 1 argument, got %d",
                        (int)args.size());
                return NULL;
            }
            struct tensor_value_t *value =
                require_tensor(args[0], "std._linalg.svd");
            if (!value)
                return NULL;
            tensor_storage_ptr u;
            tensor_storage_ptr s;
            tensor_storage_ptr vt;
            tensor_error error;
            if (!tensor_svd(value->value.read(), &u, &s, &vt, &error))
                return raise_linalg_error(error);
            struct list_value_t *out = newlistval();
            out->payload->items.push_back(newtensorval(std::move(u)));
            out->payload->items.push_back(newtensorval(std::move(s)));
            out->payload->items.push_back(newtensorval(std::move(vt)));
            return (struct value_t *)out;
        }
        case B_linalg_cholesky: {
            if (args.size() != 1) {
                yyerror("std._linalg.cholesky expects 1 argument, got %d",
                        (int)args.size());
                return NULL;
            }
            struct tensor_value_t *value =
                require_tensor(args[0], "std._linalg.cholesky");
            if (!value)
                return NULL;
            tensor_storage_ptr result;
            tensor_error error;
            if (!tensor_cholesky(value->value.read(), &result, &error))
                return raise_linalg_error(error);
            return newtensorval(std::move(result));
        }
        case B_linalg_lstsq: {
            if (args.size() != 2) {
                yyerror("std._linalg.lstsq expects 2 arguments, got %d",
                        (int)args.size());
                return NULL;
            }
            struct tensor_value_t *left =
                require_tensor(args[0], "std._linalg.lstsq");
            struct tensor_value_t *right =
                require_tensor(args[1], "std._linalg.lstsq");
            if (!left || !right)
                return NULL;
            tensor_storage_ptr result;
            tensor_error error;
            if (!tensor_lstsq(left->value.read(), right->value.read(),
                              &result, &error))
                return raise_linalg_error(error);
            return newtensorval(std::move(result));
        }
        case B_linalg_eigh: {
            if (args.size() != 1) {
                yyerror("std._linalg.eigh expects 1 argument, got %d",
                        (int)args.size());
                return NULL;
            }
            struct tensor_value_t *value =
                require_tensor(args[0], "std._linalg.eigh");
            if (!value)
                return NULL;
            tensor_storage_ptr values;
            tensor_storage_ptr vectors;
            tensor_error error;
            if (!tensor_eigh(value->value.read(), &values, &vectors, &error))
                return raise_linalg_error(error);
            struct list_value_t *out = newlistval();
            out->payload->items.push_back(newtensorval(std::move(values)));
            out->payload->items.push_back(newtensorval(std::move(vectors)));
            return (struct value_t *)out;
        }
        case B_linalg_eigvals: {
            if (args.size() != 1) {
                yyerror("std._linalg.eigvals expects 1 argument, got %d",
                        (int)args.size());
                return NULL;
            }
            struct tensor_value_t *value =
                require_tensor(args[0], "std._linalg.eigvals");
            if (!value)
                return NULL;
            tensor_storage_ptr real;
            tensor_storage_ptr imag;
            tensor_error error;
            if (!tensor_eigvals(value->value.read(), &real, &imag, &error))
                return raise_linalg_error(error);
            struct list_value_t *out = newlistval();
            out->payload->items.push_back(newtensorval(std::move(real)));
            out->payload->items.push_back(newtensorval(std::move(imag)));
            return (struct value_t *)out;
        }
        case B_linalg_eig: {
            if (args.size() != 1) {
                yyerror("std._linalg.eig expects 1 argument, got %d",
                        (int)args.size());
                return NULL;
            }
            struct tensor_value_t *value =
                require_tensor(args[0], "std._linalg.eig");
            if (!value)
                return NULL;
            tensor_storage_ptr values_real;
            tensor_storage_ptr values_imag;
            tensor_storage_ptr vectors_real;
            tensor_storage_ptr vectors_imag;
            tensor_error error;
            if (!tensor_eig(value->value.read(), &values_real, &values_imag,
                            &vectors_real, &vectors_imag, &error))
                return raise_linalg_error(error);
            struct list_value_t *out = newlistval();
            out->payload->items.push_back(
                newtensorval(std::move(values_real)));
            out->payload->items.push_back(
                newtensorval(std::move(values_imag)));
            out->payload->items.push_back(
                newtensorval(std::move(vectors_real)));
            out->payload->items.push_back(
                newtensorval(std::move(vectors_imag)));
            return (struct value_t *)out;
        }
        case B_linalg_complex_solve: {
            if (args.size() != 4) {
                yyerror("std._linalg.complex_solve expects 4 arguments, got %d",
                        (int)args.size());
                return NULL;
            }
            struct tensor_value_t *a_real =
                require_tensor(args[0], "std._linalg.complex_solve");
            struct tensor_value_t *a_imag =
                require_tensor(args[1], "std._linalg.complex_solve");
            struct tensor_value_t *b_real =
                require_tensor(args[2], "std._linalg.complex_solve");
            struct tensor_value_t *b_imag =
                require_tensor(args[3], "std._linalg.complex_solve");
            if (!a_real || !a_imag || !b_real || !b_imag)
                return NULL;
            tensor_storage_ptr out_real;
            tensor_storage_ptr out_imag;
            tensor_error error;
            if (!tensor_complex_solve(
                    a_real->value.read(), a_imag->value.read(),
                    b_real->value.read(), b_imag->value.read(), &out_real,
                    &out_imag, &error))
                return raise_linalg_error(error);
            struct list_value_t *out = newlistval();
            out->payload->items.push_back(newtensorval(std::move(out_real)));
            out->payload->items.push_back(newtensorval(std::move(out_imag)));
            return (struct value_t *)out;
        }
        case B_linalg_complex_inverse: {
            if (args.size() != 2) {
                yyerror(
                    "std._linalg.complex_inverse expects 2 arguments, got %d",
                    (int)args.size());
                return NULL;
            }
            struct tensor_value_t *a_real =
                require_tensor(args[0], "std._linalg.complex_inverse");
            struct tensor_value_t *a_imag =
                require_tensor(args[1], "std._linalg.complex_inverse");
            if (!a_real || !a_imag)
                return NULL;
            tensor_storage_ptr out_real;
            tensor_storage_ptr out_imag;
            tensor_error error;
            if (!tensor_complex_inverse(a_real->value.read(),
                                        a_imag->value.read(), &out_real,
                                        &out_imag, &error))
                return raise_linalg_error(error);
            struct list_value_t *out = newlistval();
            out->payload->items.push_back(newtensorval(std::move(out_real)));
            out->payload->items.push_back(newtensorval(std::move(out_imag)));
            return (struct value_t *)out;
        }
        case B_linalg_complex_det: {
            if (args.size() != 2) {
                yyerror("std._linalg.complex_det expects 2 arguments, got %d",
                        (int)args.size());
                return NULL;
            }
            struct tensor_value_t *a_real =
                require_tensor(args[0], "std._linalg.complex_det");
            struct tensor_value_t *a_imag =
                require_tensor(args[1], "std._linalg.complex_det");
            if (!a_real || !a_imag)
                return NULL;
            tensor_storage_ptr out_real;
            tensor_storage_ptr out_imag;
            tensor_error error;
            if (!tensor_complex_det(a_real->value.read(),
                                    a_imag->value.read(), &out_real,
                                    &out_imag, &error))
                return raise_linalg_error(error);
            struct list_value_t *out = newlistval();
            out->payload->items.push_back(newtensorval(std::move(out_real)));
            out->payload->items.push_back(newtensorval(std::move(out_imag)));
            return (struct value_t *)out;
        }
        case B_linalg_complex_eig: {
            if (args.size() != 2) {
                yyerror("std._linalg.complex_eig expects 2 arguments, got %d",
                        (int)args.size());
                return NULL;
            }
            struct tensor_value_t *a_real =
                require_tensor(args[0], "std._linalg.complex_eig");
            struct tensor_value_t *a_imag =
                require_tensor(args[1], "std._linalg.complex_eig");
            if (!a_real || !a_imag)
                return NULL;
            tensor_storage_ptr values_real;
            tensor_storage_ptr values_imag;
            tensor_storage_ptr vectors_real;
            tensor_storage_ptr vectors_imag;
            tensor_error error;
            if (!tensor_complex_eig(a_real->value.read(), a_imag->value.read(),
                                    &values_real, &values_imag,
                                    &vectors_real, &vectors_imag, &error))
                return raise_linalg_error(error);
            struct list_value_t *out = newlistval();
            out->payload->items.push_back(
                newtensorval(std::move(values_real)));
            out->payload->items.push_back(
                newtensorval(std::move(values_imag)));
            out->payload->items.push_back(
                newtensorval(std::move(vectors_real)));
            out->payload->items.push_back(
                newtensorval(std::move(vectors_imag)));
            return (struct value_t *)out;
        }
        case B_linalg_complex_eigvals: {
            if (args.size() != 2) {
                yyerror(
                    "std._linalg.complex_eigvals expects 2 arguments, got %d",
                    (int)args.size());
                return NULL;
            }
            struct tensor_value_t *a_real =
                require_tensor(args[0], "std._linalg.complex_eigvals");
            struct tensor_value_t *a_imag =
                require_tensor(args[1], "std._linalg.complex_eigvals");
            if (!a_real || !a_imag)
                return NULL;
            tensor_storage_ptr values_real;
            tensor_storage_ptr values_imag;
            tensor_error error;
            if (!tensor_complex_eigvals(a_real->value.read(),
                                        a_imag->value.read(), &values_real,
                                        &values_imag, &error))
                return raise_linalg_error(error);
            struct list_value_t *out = newlistval();
            out->payload->items.push_back(
                newtensorval(std::move(values_real)));
            out->payload->items.push_back(
                newtensorval(std::move(values_imag)));
            return (struct value_t *)out;
        }
        case B_linalg_identity: {
            if (args.size() < 1 || args.size() > 2) {
                yyerror("std._linalg.identity expects 1 or 2 arguments, got %d",
                        (int)args.size());
                return NULL;
            }
            if (!args[0] || args[0]->type != T_int ||
                ((struct int_value_t *)args[0])->value < 0) {
                tensor_error error;
                error.set("tensor.shape",
                          "identity size must be a non-negative integer");
                return raise_linalg_error(error);
            }
            tensor_dtype dtype = TENSOR_F64;
            if (args.size() == 2) {
                tensor_error error;
                if (!tensor_builtin::tensor_dtype_enum_arg(args[1], dtype,
                                                           error))
                    return raise_linalg_error(error);
            }
            tensor_error error;
            tensor_storage_ptr result;
            if (!tensor_identity(
                    dtype, (std::size_t)((struct int_value_t *)args[0])->value,
                    &result, &error))
                return raise_linalg_error(error);
            return newtensorval(std::move(result));
        }
        case B_linalg_diag: {
            if (args.size() != 1) {
                yyerror("std._linalg.diag expects 1 argument, got %d",
                        (int)args.size());
                return NULL;
            }
            struct tensor_value_t *value =
                require_tensor(args[0], "std._linalg.diag");
            if (!value)
                return NULL;
            const tensor_storage_ptr &storage = value->value.read();
            if (!storage) {
                tensor_error error;
                error.set("tensor.shape", "cannot build diag from an empty tensor");
                return raise_linalg_error(error);
            }
            tensor_error error;
            tensor_storage_ptr result;
            if (!tensor_diag(storage, &result, &error))
                return raise_linalg_error(error);
            return newtensorval(std::move(result));
        }
        default:
            yyerror("unknown built-in function %d", functype);
            return NULL;
    }
}
