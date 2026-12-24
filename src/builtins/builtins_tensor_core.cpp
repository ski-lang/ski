#include "builtins_tensor_internal.h"

#include "tensor_parallel.h"

#include <cmath>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

using namespace tensor_builtin;

namespace {

bool shape_arg(struct value_t *value, std::vector<std::size_t> &shape,
               tensor_error &error) {
    if (!value || value->type != T_list) {
        error.set("tensor.shape", "shape must be a list of non-negative ints");
        return false;
    }
    const auto &items = ((struct list_value_t *)value)->payload->items;
    if (items.size() > kMaxTensorRank) {
        error.set("tensor.rank",
                  "tensor rank exceeds " +
                      std::to_string(kMaxTensorRank));
        return false;
    }
    shape.clear();
    shape.reserve(items.size());
    for (struct value_t *item : items) {
        if (!item || item->type != T_int ||
            ((struct int_value_t *)item)->value < 0) {
            error.set("tensor.shape",
                      "shape entries must be non-negative integers");
            return false;
        }
        shape.push_back((std::size_t)((struct int_value_t *)item)->value);
    }
    return true;
}

bool nonnegative_int_arg(struct value_t *value, const char *what,
                         std::size_t &out, tensor_error &error) {
    if (!value || value->type != T_int ||
        ((struct int_value_t *)value)->value < 0) {
        error.set("tensor.index",
                  std::string(what) + " must be a non-negative integer");
        return false;
    }
    out = (std::size_t)((struct int_value_t *)value)->value;
    return true;
}

bool int64_arg(struct value_t *value, const char *what, std::int64_t &out,
               tensor_error &error) {
    if (!value || value->type != T_int) {
        error.set("tensor.index",
                  std::string(what) + " must be an integer");
        return false;
    }
    out = (std::int64_t)((struct int_value_t *)value)->value;
    return true;
}

bool nonnegative_int_list_arg(struct value_t *value, const char *what,
                              std::vector<std::size_t> &out,
                              tensor_error &error) {
    if (!value || value->type != T_list) {
        error.set("tensor.shape",
                  std::string(what) + " must be a list of non-negative ints");
        return false;
    }
    const auto &items = ((struct list_value_t *)value)->payload->items;
    out.clear();
    out.reserve(items.size());
    for (struct value_t *item : items) {
        std::size_t parsed = 0;
        if (!nonnegative_int_arg(item, what, parsed, error))
            return false;
        out.push_back(parsed);
    }
    return true;
}

bool parse_pad_spec(struct value_t *value, std::size_t rank,
                    std::vector<std::pair<std::size_t, std::size_t>> &pads,
                    tensor_error &error) {
    if (!value || value->type != T_list) {
        error.set("tensor.shape",
                  "pad pads must be a list of [before, after] pairs");
        return false;
    }
    const auto &items = ((struct list_value_t *)value)->payload->items;
    if (items.size() != rank) {
        error.set("tensor.rank",
                  "pad pads length must equal tensor rank");
        return false;
    }
    pads.clear();
    pads.reserve(rank);
    for (struct value_t *item : items) {
        if (!item || item->type != T_list) {
            error.set("tensor.shape",
                      "pad pads entries must be [before, after] pairs");
            return false;
        }
        const auto &pair = ((struct list_value_t *)item)->payload->items;
        if (pair.size() != 2 || !pair[0] || !pair[1] ||
            pair[0]->type != T_int || pair[1]->type != T_int ||
            ((struct int_value_t *)pair[0])->value < 0 ||
            ((struct int_value_t *)pair[1])->value < 0) {
            error.set("tensor.shape",
                      "pad pads entries must be non-negative integer pairs");
            return false;
        }
        pads.emplace_back(
            static_cast<std::size_t>(((struct int_value_t *)pair[0])->value),
            static_cast<std::size_t>(((struct int_value_t *)pair[1])->value));
    }
    return true;
}

bool dtype_arg(struct value_t *value, tensor_dtype &dtype,
               tensor_error &error) {
    return tensor_dtype_enum_arg(value, dtype, error);
}

bool optional_dtype(const std::vector<struct value_t *> &args,
                    std::size_t index, tensor_dtype &dtype,
                    tensor_error &error) {
    if (args.size() <= index)
        return true;
    return dtype_arg(args[index], dtype, error);
}

bool optional_bool(const std::vector<struct value_t *> &args,
                   std::size_t index, bool &out, tensor_error &error) {
    if (args.size() <= index)
        return true;
    if (!args[index] || args[index]->type != T_bool) {
        error.set("tensor.invalid_value", "optional flag must be a bool");
        return false;
    }
    out = ((struct bool_value_t *)args[index])->value;
    return true;
}

bool read_int_element(const tensor_storage &storage, std::size_t index,
                      std::int64_t &out) {
    std::size_t offset = 0;
    if (!storage.flat_byte_offset(index, &offset))
        return false;
    const unsigned char *p = storage.host_bytes() + offset;
    switch (storage.dtype) {
        case TENSOR_I8: {
            std::int8_t value = 0;
            std::memcpy(&value, p, sizeof(value));
            out = value;
            return true;
        }
        case TENSOR_I16: {
            std::int16_t value = 0;
            std::memcpy(&value, p, sizeof(value));
            out = value;
            return true;
        }
        case TENSOR_I32: {
            std::int32_t value = 0;
            std::memcpy(&value, p, sizeof(value));
            out = value;
            return true;
        }
        case TENSOR_I64:
            std::memcpy(&out, p, sizeof(out));
            return true;
        default:
            return false;
    }
}

tensor_storage_ptr fill_scalar_tensor(const std::vector<std::size_t> &shape,
                                      tensor_dtype dtype, struct value_t *value,
                                      tensor_error &error) {
    tensor_storage_ptr storage = tensor_new_storage(dtype, shape, &error);
    if (!storage)
        return nullptr;
    for (std::size_t i = 0; i < storage->count(); ++i) {
        if (value && value->type == T_int &&
            (dtype == TENSOR_I8 || dtype == TENSOR_I16 ||
             dtype == TENSOR_I32 || dtype == TENSOR_I64)) {
            if (!tensor_write_int64(
                    *storage, i,
                    (std::int64_t)((struct int_value_t *)value)->value,
                    &error))
                return nullptr;
        } else if (!tensor_write_double(*storage, i, as_double(value),
                                        &error)) {
            return nullptr;
        }
    }
    return storage;
}

bool tensor_axis_from_functype(int functype, tensor_axis_op &op) {
    switch (functype) {
        case B_tensor_sum_axis: op = TENSOR_AXIS_SUM; return true;
        case B_tensor_mean_axis: op = TENSOR_AXIS_MEAN; return true;
        case B_tensor_min_axis: op = TENSOR_AXIS_MIN; return true;
        case B_tensor_max_axis: op = TENSOR_AXIS_MAX; return true;
        case B_tensor_argmax_axis: op = TENSOR_AXIS_ARGMAX; return true;
        case B_tensor_argmin_axis: op = TENSOR_AXIS_ARGMIN; return true;
        default: return false;
    }
}

} // namespace

struct value_t *call_tensor_core_builtin(
    int functype, const std::vector<struct value_t *> &args) {
    tensor_error error;
    switch (functype) {
        case B_tensor_sum_axis:
        case B_tensor_mean_axis:
        case B_tensor_min_axis:
        case B_tensor_max_axis:
        case B_tensor_argmax_axis:
        case B_tensor_argmin_axis: {
            if (!check_arity_range(functype, args.size(), 2, 3))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            std::size_t dim = 0;
            if (!nonnegative_int_arg(args[1], "reduction dimension", dim,
                                     error))
                return raise_tensor_error(error);
            bool keepdim = false;
            if (!optional_bool(args, 2, keepdim, error))
                return raise_tensor_error(error);
            tensor_axis_op op = TENSOR_AXIS_SUM;
            if (!tensor_axis_from_functype(functype, op)) {
                yyerror("unknown tensor axis reduction");
                return NULL;
            }
            tensor_storage_ptr result;
            if (!tensor_reduce_axis(tensor_storage_of(value), op, dim,
                                    keepdim, &result, &error))
                return raise_tensor_error(error);
            return newtensorval(std::move(result));
        }
        case B_tensor_argmax:
        case B_tensor_argmin: {
            if (!check_arity(functype, args.size(), 1))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            std::int64_t index = 0;
            if (!tensor_arg_reduce_flat(tensor_storage_of(value),
                                        functype == B_tensor_argmax, &index,
                                        &error))
                return raise_tensor_error(error);
            return newintval((long long)index);
        }
        case B_tensor_permute: {
            if (!check_arity(functype, args.size(), 2))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            std::vector<std::size_t> axes;
            if (!nonnegative_int_list_arg(args[1], "permute axes", axes,
                                          error))
                return raise_tensor_error(error);
            tensor_storage_ptr result;
            if (!tensor_permute_view(tensor_storage_of(value), axes, &result,
                                     &error))
                return raise_tensor_error(error);
            return newtensorval(std::move(result));
        }
        case B_tensor_squeeze: {
            if (!check_arity_range(functype, args.size(), 1, 2))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            std::vector<std::size_t> dims;
            if (args.size() == 2) {
                std::size_t dim = 0;
                if (!nonnegative_int_arg(args[1], "squeeze dimension", dim,
                                         error))
                    return raise_tensor_error(error);
                dims.push_back(dim);
            }
            tensor_storage_ptr result;
            if (!tensor_squeeze_view(tensor_storage_of(value), dims, &result,
                                     &error))
                return raise_tensor_error(error);
            return newtensorval(std::move(result));
        }
        case B_tensor_unsqueeze: {
            if (!check_arity(functype, args.size(), 2))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            std::size_t dim = 0;
            if (!nonnegative_int_arg(args[1], "unsqueeze dimension", dim,
                                     error))
                return raise_tensor_error(error);
            tensor_storage_ptr result;
            if (!tensor_unsqueeze_view(tensor_storage_of(value), dim, &result,
                                       &error))
                return raise_tensor_error(error);
            return newtensorval(std::move(result));
        }
        case B_tensor_slice_multi: {
            if (!check_arity(functype, args.size(), 3))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            std::vector<std::size_t> starts;
            std::vector<std::size_t> stops;
            if (!nonnegative_int_list_arg(args[1], "slice starts", starts,
                                          error) ||
                !nonnegative_int_list_arg(args[2], "slice stops", stops,
                                          error))
                return raise_tensor_error(error);
            tensor_storage_ptr result;
            if (!tensor_slice_multi_view(tensor_storage_of(value), starts,
                                         stops, &result, &error))
                return raise_tensor_error(error);
            return newtensorval(std::move(result));
        }
        case B_tensor_at: {
            if (!check_arity(functype, args.size(), 2))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            std::vector<std::size_t> indices;
            if (!nonnegative_int_list_arg(args[1], "tensor index", indices,
                                          error))
                return raise_tensor_error(error);
            double real = 0.0;
            double imag = 0.0;
            const tensor_storage_ptr &storage = tensor_storage_of(value);
            if (!tensor_read_at(storage, indices, &real, &imag, &error))
                return raise_tensor_error(error);
            if (imag != 0.0 ||
                (storage && tensor_dtype_is_complex(storage->dtype))) {
                error.set("tensor.unsupported_dtype",
                          "tensor.at cannot return a complex scalar; "
                          "use get_pair");
                return raise_tensor_error(error);
            }
            if (storage && (storage->dtype == TENSOR_I8 ||
                            storage->dtype == TENSOR_I16 ||
                            storage->dtype == TENSOR_I32 ||
                            storage->dtype == TENSOR_I64)) {
                std::size_t flat = 0;
                for (std::size_t i = 0; i < indices.size(); ++i)
                    flat = flat * storage->shape[i] + indices[i];
                std::int64_t integer = 0;
                if (!read_int_element(*storage, flat, integer)) {
                    error.set("tensor.index", "invalid tensor element index");
                    return raise_tensor_error(error);
                }
                return newintval(static_cast<long long>(integer));
            }
            return newfloatval(real);
        }
        case B_tensor_take: {
            if (!check_arity(functype, args.size(), 2))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            struct tensor_value_t *indices = require_tensor(functype, args[1]);
            if (!value || !indices)
                return NULL;
            const tensor_storage_ptr &index_storage =
                tensor_storage_of(indices);
            if (!index_storage) {
                error.set("tensor.shape", "take requires a non-empty index");
                return raise_tensor_error(error);
            }
            if (index_storage->dtype != TENSOR_I8 &&
                index_storage->dtype != TENSOR_I16 &&
                index_storage->dtype != TENSOR_I32 &&
                index_storage->dtype != TENSOR_I64) {
                error.set("tensor.dtype_mismatch",
                          "tensor.take indices must be i8, i16, i32 or i64");
                return raise_tensor_error(error);
            }
            std::vector<std::int64_t> parsed(index_storage->count());
            for (std::size_t i = 0; i < parsed.size(); ++i) {
                if (!read_int_element(*index_storage, i, parsed[i])) {
                    error.set("tensor.index", "invalid take index");
                    return raise_tensor_error(error);
                }
            }
            tensor_storage_ptr result;
            if (!tensor_take(tensor_storage_of(value), parsed,
                             index_storage->shape, &result, &error))
                return raise_tensor_error(error);
            return newtensorval(std::move(result));
        }
        case B_tensor_abs:
        case B_tensor_sqrt:
        case B_tensor_exp:
        case B_tensor_log:
        case B_tensor_tanh:
        case B_tensor_sin:
        case B_tensor_cos: {
            if (!check_arity(functype, args.size(), 1))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            tensor_unary_op op = TENSOR_UNARY_ABS;
            if (functype == B_tensor_sqrt)
                op = TENSOR_UNARY_SQRT;
            else if (functype == B_tensor_exp)
                op = TENSOR_UNARY_EXP;
            else if (functype == B_tensor_log)
                op = TENSOR_UNARY_LOG;
            else if (functype == B_tensor_tanh)
                op = TENSOR_UNARY_TANH;
            else if (functype == B_tensor_sin)
                op = TENSOR_UNARY_SIN;
            else if (functype == B_tensor_cos)
                op = TENSOR_UNARY_COS;
            tensor_storage_ptr result;
            if (!tensor_unary(tensor_storage_of(value), op, &result, &error))
                return raise_tensor_error(error);
            return newtensorval(std::move(result));
        }
        case B_tensor_attention_backward: {
            if (!check_arity_range(functype, args.size(), 5, 10))
                return NULL;
            struct tensor_value_t *query = require_tensor(functype, args[0]);
            struct tensor_value_t *key = require_tensor(functype, args[1]);
            struct tensor_value_t *value = require_tensor(functype, args[2]);
            struct tensor_value_t *output = require_tensor(functype, args[3]);
            struct tensor_value_t *grad_output =
                require_tensor(functype, args[4]);
            if (!query || !key || !value || !output || !grad_output)
                return NULL;
            tensor_storage_ptr mask;
            if (args.size() >= 6 && args[5] && args[5]->type != T_null) {
                struct tensor_value_t *item = require_tensor(functype, args[5]);
                if (!item)
                    return NULL;
                mask = tensor_storage_of(item);
            }
            tensor_storage_ptr bias;
            if (args.size() >= 7 && args[6] && args[6]->type != T_null) {
                struct tensor_value_t *item = require_tensor(functype, args[6]);
                if (!item)
                    return NULL;
                bias = tensor_storage_of(item);
            }
            bool has_scale = false;
            double scale = 0.0;
            if (args.size() >= 8 && args[7] && args[7]->type != T_null) {
                has_scale = true;
                scale = as_double(args[7]);
            }
            bool causal = false;
            if (!optional_bool(args, 8, causal, error))
                return raise_tensor_error(error);
            std::size_t causal_offset = 0;
            if (args.size() >= 10 &&
                !nonnegative_int_arg(args[9], "attention_backward offset",
                                     causal_offset, error))
                return raise_tensor_error(error);
            tensor_storage_ptr dq;
            tensor_storage_ptr dk;
            tensor_storage_ptr dv;
            if (!tensor_attention_backward(
                    tensor_storage_of(query), tensor_storage_of(key),
                    tensor_storage_of(value), tensor_storage_of(output),
                    tensor_storage_of(grad_output), mask, bias, has_scale,
                    scale, causal, (std::int64_t)causal_offset, &dq, &dk,
                    &dv, &error))
                return raise_tensor_error(error);
            struct list_value_t *parts = newlistval();
            parts->payload->items.push_back(newtensorval(std::move(dq)));
            parts->payload->items.push_back(newtensorval(std::move(dk)));
            parts->payload->items.push_back(newtensorval(std::move(dv)));
            return (struct value_t *)parts;
        }
        case B_tensor_attention: {
            if (!check_arity_range(functype, args.size(), 3, 8))
                return NULL;
            struct tensor_value_t *query = require_tensor(functype, args[0]);
            struct tensor_value_t *key = require_tensor(functype, args[1]);
            struct tensor_value_t *value = require_tensor(functype, args[2]);
            if (!query || !key || !value)
                return NULL;
            tensor_storage_ptr mask;
            if (args.size() >= 4 && args[3] && args[3]->type != T_null) {
                struct tensor_value_t *item = require_tensor(functype, args[3]);
                if (!item)
                    return NULL;
                mask = tensor_storage_of(item);
            }
            bool has_scale = false;
            double scale = 0.0;
            if (args.size() >= 5 && args[4] && args[4]->type != T_null) {
                has_scale = true;
                scale = as_double(args[4]);
            }
            bool causal = false;
            if (!optional_bool(args, 5, causal, error))
                return raise_tensor_error(error);
            std::size_t causal_offset = 0;
            if (args.size() >= 7 &&
                !nonnegative_int_arg(args[6], "attention causal offset",
                                     causal_offset, error))
                return raise_tensor_error(error);
            tensor_storage_ptr bias;
            if (args.size() >= 8 && args[7] && args[7]->type != T_null) {
                struct tensor_value_t *item = require_tensor(functype, args[7]);
                if (!item)
                    return NULL;
                bias = tensor_storage_of(item);
            }
            tensor_storage_ptr result;
            if (!tensor_attention(tensor_storage_of(query),
                                  tensor_storage_of(key),
                                  tensor_storage_of(value), mask, bias,
                                  has_scale, scale, causal,
                                  (std::int64_t)causal_offset,
                                  &result, &error))
                return raise_tensor_error(error);
            return newtensorval(std::move(result));
        }
        case B_tensor_sum_squares:
        case B_tensor_max_abs: {
            if (!check_arity(functype, args.size(), 1))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            tensor_number reduced;
            const bool ok =
                functype == B_tensor_sum_squares
                    ? tensor_sum_squares(tensor_storage_of(value), &reduced,
                                         &error)
                    : tensor_max_abs(tensor_storage_of(value), &reduced,
                                     &error);
            if (!ok)
                return raise_tensor_error(error);
            return newfloatval(reduced.real);
        }
        case B_tensor_rms_norm: {
            if (!check_arity_range(functype, args.size(), 1, 3))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            double eps = 0.00001;
            if (args.size() >= 2)
                eps = as_double(args[1]);
            tensor_storage_ptr weight;
            if (args.size() >= 3 && args[2] && args[2]->type != T_null) {
                struct tensor_value_t *item = require_tensor(functype, args[2]);
                if (!item)
                    return NULL;
                weight = tensor_storage_of(item);
            }
            tensor_storage_ptr result;
            if (!tensor_rms_norm(tensor_storage_of(value), eps, weight,
                                 &result, &error))
                return raise_tensor_error(error);
            return newtensorval(std::move(result));
        }
        case B_tensor_layer_norm: {
            if (!check_arity_range(functype, args.size(), 1, 5))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            double eps = 0.00001;
            if (args.size() >= 2)
                eps = as_double(args[1]);
            tensor_storage_ptr weight;
            tensor_storage_ptr bias;
            tensor_storage_ptr residual;
            if (args.size() >= 3 && args[2] && args[2]->type != T_null) {
                struct tensor_value_t *item = require_tensor(functype, args[2]);
                if (!item)
                    return NULL;
                weight = tensor_storage_of(item);
            }
            if (args.size() >= 4 && args[3] && args[3]->type != T_null) {
                struct tensor_value_t *item = require_tensor(functype, args[3]);
                if (!item)
                    return NULL;
                bias = tensor_storage_of(item);
            }
            if (args.size() >= 5 && args[4] && args[4]->type != T_null) {
                struct tensor_value_t *item = require_tensor(functype, args[4]);
                if (!item)
                    return NULL;
                residual = tensor_storage_of(item);
            }
            tensor_storage_ptr result;
            if (!tensor_layer_norm(tensor_storage_of(value), eps, weight,
                                   bias, residual, &result, &error))
                return raise_tensor_error(error);
            return newtensorval(std::move(result));
        }
        case B_tensor_matmul_epilogue: {
            if (!check_arity_range(functype, args.size(), 2, 4))
                return NULL;
            struct tensor_value_t *left = require_tensor(functype, args[0]);
            struct tensor_value_t *right = require_tensor(functype, args[1]);
            if (!left || !right)
                return NULL;
            tensor_storage_ptr bias;
            if (args.size() >= 3 && args[2] && args[2]->type != T_null) {
                struct tensor_value_t *bias_value =
                    require_tensor(functype, args[2]);
                if (!bias_value)
                    return NULL;
                bias = tensor_storage_of(bias_value);
            }
            std::size_t activation = 0;
            if (args.size() >= 4 &&
                !nonnegative_int_arg(args[3], "matmul_epilogue activation",
                                     activation, error))
                return raise_tensor_error(error);
            tensor_storage_ptr result;
            if (!tensor_matmul_epilogue(tensor_storage_of(left),
                                        tensor_storage_of(right), bias,
                                        (int)activation, &result, &error))
                return raise_tensor_error(error);
            return newtensorval(std::move(result));
        }
        case B_tensor_mul_add: {
            if (!check_arity(functype, args.size(), 3))
                return NULL;
            struct tensor_value_t *left = require_tensor(functype, args[0]);
            struct tensor_value_t *right = require_tensor(functype, args[1]);
            struct tensor_value_t *addend = require_tensor(functype, args[2]);
            if (!left || !right || !addend)
                return NULL;
            tensor_storage_ptr result;
            if (!tensor_mul_add(tensor_storage_of(left),
                                tensor_storage_of(right),
                                tensor_storage_of(addend), &result, &error))
                return raise_tensor_error(error);
            return newtensorval(std::move(result));
        }
        case B_tensor_scale_add: {
            if (!check_arity(functype, args.size(), 3))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            const double factor = as_double(args[1]);
            const double addend = as_double(args[2]);
            tensor_storage_ptr result;
            if (!tensor_scale_add(tensor_storage_of(value), factor, addend,
                                  &result, &error))
                return raise_tensor_error(error);
            return newtensorval(std::move(result));
        }
        case B_tensor_lerp_assign: {
            if (!check_arity(functype, args.size(), 4))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            struct tensor_value_t *other = require_tensor(functype, args[1]);
            if (!value || !other)
                return NULL;
            const double self_factor = as_double(args[2]);
            const double other_factor = as_double(args[3]);
            tensor_storage_ptr target = tensor_storage_of(value);
            if (!tensor_lerp_assign(target, tensor_storage_of(other),
                                   self_factor, other_factor, &error))
                return raise_tensor_error(error);
            return newtensorval(std::move(target));
        }
        case B_tensor_add_bias: {
            if (!check_arity(functype, args.size(), 2))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            struct tensor_value_t *bias = require_tensor(functype, args[1]);
            if (!value || !bias)
                return NULL;
            tensor_storage_ptr result;
            if (!tensor_add_bias(tensor_storage_of(value),
                                 tensor_storage_of(bias), &result, &error))
                return raise_tensor_error(error);
            return newtensorval(std::move(result));
        }
        case B_tensor_cross_entropy: {
            if (!check_arity(functype, args.size(), 2))
                return NULL;
            struct tensor_value_t *logits = require_tensor(functype, args[0]);
            struct tensor_value_t *targets = require_tensor(functype, args[1]);
            if (!logits || !targets)
                return NULL;
            tensor_number value;
            if (!tensor_cross_entropy(tensor_storage_of(logits),
                                     tensor_storage_of(targets), &value,
                                     &error))
                return raise_tensor_error(error);
            return newfloatval(value.real);
        }
        case B_tensor_pow: {
            if (!check_arity(functype, args.size(), 2))
                return NULL;
            struct tensor_value_t *left = require_tensor(functype, args[0]);
            struct tensor_value_t *right = require_tensor(functype, args[1]);
            if (!left || !right)
                return NULL;
            tensor_storage_ptr result;
            if (!tensor_pow(tensor_storage_of(left), tensor_storage_of(right),
                            &result, &error))
                return raise_tensor_error(error);
            return newtensorval(std::move(result));
        }
        case B_tensor_where: {
            if (!check_arity(functype, args.size(), 3))
                return NULL;
            struct tensor_value_t *cond = require_tensor(functype, args[0]);
            if (!cond)
                return NULL;
            const tensor_storage_ptr &cond_storage = tensor_storage_of(cond);
            if (!cond_storage) {
                error.set("tensor.shape", "where requires a condition tensor");
                return raise_tensor_error(error);
            }
            tensor_dtype dtype = TENSOR_F64;
            if (args[1] && args[1]->type == T_tensor) {
                dtype = tensor_storage_of((struct tensor_value_t *)args[1])
                            ->dtype;
            } else if (args[2] && args[2]->type == T_tensor) {
                dtype = tensor_storage_of((struct tensor_value_t *)args[2])
                            ->dtype;
            }
            tensor_storage_ptr left;
            tensor_storage_ptr right;
            if (args[1] && args[1]->type == T_tensor) {
                left = tensor_storage_of((struct tensor_value_t *)args[1]);
            } else if (is_numeric(args[1])) {
                left = fill_scalar_tensor(cond_storage->shape, dtype, args[1],
                                          error);
                if (!left)
                    return raise_tensor_error(error);
            } else {
                yyerror("%s expects numeric or tensor branches",
                        tensor_builtin_name(functype));
                return NULL;
            }
            if (args[2] && args[2]->type == T_tensor) {
                right = tensor_storage_of((struct tensor_value_t *)args[2]);
            } else if (is_numeric(args[2])) {
                right = fill_scalar_tensor(cond_storage->shape, dtype, args[2],
                                           error);
                if (!right)
                    return raise_tensor_error(error);
            } else {
                yyerror("%s expects numeric or tensor branches",
                        tensor_builtin_name(functype));
                return NULL;
            }
            tensor_storage_ptr result;
            if (!tensor_where(cond_storage, left, right, &result, &error))
                return raise_tensor_error(error);
            return newtensorval(std::move(result));
        }
        case B_tensor_clamp: {
            if (!check_arity(functype, args.size(), 3))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            if (!is_numeric(args[1]) || !is_numeric(args[2])) {
                yyerror("%s expects numeric bounds",
                        tensor_builtin_name(functype));
                return NULL;
            }
            tensor_storage_ptr result;
            if (!tensor_clamp(tensor_storage_of(value), true, as_double(args[1]),
                              true, as_double(args[2]), &result, &error))
                return raise_tensor_error(error);
            return newtensorval(std::move(result));
        }
        case B_tensor_to_bytes: {
            if (!check_arity(functype, args.size(), 1))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            std::string bytes;
            if (!tensor_to_bytes(tensor_storage_of(value), &bytes, &error))
                return raise_tensor_error(error);
            return newbytesval(std::move(bytes));
        }
        case B_tensor_from_bytes: {
            if (!check_arity_range(functype, args.size(), 1, 2))
                return NULL;
            if (!args[0] || args[0]->type != T_bytes) {
                yyerror("%s expects bytes, got %s",
                        tensor_builtin_name(functype), typename_of(args[0]));
                return NULL;
            }
            const std::string &bytes =
                ((struct bytes_value_t *)args[0])->value;
            tensor_storage_ptr storage;
            if (!tensor_from_bytes(bytes, &storage, &error))
                return raise_tensor_error(error);
            if (args.size() == 2) {
                tensor_dtype dtype = storage->dtype;
                if (!dtype_arg(args[1], dtype, error))
                    return raise_tensor_error(error);
                if (dtype != storage->dtype) {
                    tensor_storage_ptr converted =
                        tensor_astype_copy(storage, dtype, &error);
                    if (!converted)
                        return raise_tensor_error(error);
                    storage = std::move(converted);
                }
            }
            return newtensorval(std::move(storage));
        }
        case B_tensor_rand:
        case B_tensor_randn: {
            if (!check_arity_range(functype, args.size(), 1, 2))
                return NULL;
            std::vector<std::size_t> shape;
            if (!shape_arg(args[0], shape, error))
                return raise_tensor_error(error);
            tensor_dtype dtype = TENSOR_F64;
            if (!optional_dtype(args, 1, dtype, error))
                return raise_tensor_error(error);
            tensor_storage_ptr result;
            if (!tensor_random(shape, dtype, functype == B_tensor_randn,
                               &result, &error))
                return raise_tensor_error(error);
            return newtensorval(std::move(result));
        }
        case B_tensor_randint: {
            if (!check_arity_range(functype, args.size(), 3, 4))
                return NULL;
            std::vector<std::size_t> shape;
            if (!shape_arg(args[0], shape, error))
                return raise_tensor_error(error);
            std::int64_t low = 0;
            std::int64_t high = 0;
            if (!int64_arg(args[1], "randint low", low, error) ||
                !int64_arg(args[2], "randint high", high, error))
                return raise_tensor_error(error);
            tensor_dtype dtype = TENSOR_I64;
            if (!optional_dtype(args, 3, dtype, error))
                return raise_tensor_error(error);
            tensor_storage_ptr result;
            if (!tensor_randint(shape, low, high, dtype, &result, &error))
                return raise_tensor_error(error);
            return newtensorval(std::move(result));
        }
        case B_tensor_seed: {
            if (!check_arity(functype, args.size(), 1))
                return NULL;
            std::int64_t seed = 0;
            if (!int64_arg(args[0], "seed", seed, error))
                return raise_tensor_error(error);
            tensor_rng_seed(static_cast<std::uint64_t>(seed));
            return newboolval(true);
        }
        case B_tensor_set_threads: {
            if (!check_arity(functype, args.size(), 1))
                return NULL;
            std::int64_t count = 0;
            if (!int64_arg(args[0], "threads", count, error))
                return raise_tensor_error(error);
            if (count < 0)
                count = 0;
            ski::tensor_parallel::set_threads(static_cast<int>(count));
            return newintval(ski::tensor_parallel::threads());
        }
        case B_tensor_threads: {
            if (!check_arity(functype, args.size(), 0))
                return NULL;
            return newintval(ski::tensor_parallel::threads());
        }
        case B_tensor_sort:
        case B_tensor_argsort: {
            if (!check_arity_range(functype, args.size(), 1, 3))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            bool descending = false;
            if (!optional_bool(args, 2, descending, error))
                return raise_tensor_error(error);
            tensor_storage_ptr values;
            tensor_storage_ptr indices;
            if (args.size() == 1) {
                if (!tensor_sort_flat(tensor_storage_of(value), descending,
                                      &values, &indices, &error))
                    return raise_tensor_error(error);
            } else {
                std::size_t dim = 0;
                if (!nonnegative_int_arg(args[1], "sort dimension", dim,
                                         error))
                    return raise_tensor_error(error);
                if (!tensor_sort_axis(tensor_storage_of(value), dim,
                                      descending, &values, &indices, &error))
                    return raise_tensor_error(error);
            }
            return newtensorval(functype == B_tensor_sort
                                    ? std::move(values)
                                    : std::move(indices));
        }
        case B_tensor_top_k: {
            if (!check_arity_range(functype, args.size(), 2, 3))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            std::size_t k = 0;
            if (!nonnegative_int_arg(args[1], "top_k count", k, error))
                return raise_tensor_error(error);
            const tensor_storage_ptr &storage = tensor_storage_of(value);
            if (!storage) {
                error.set("tensor.shape", "top_k requires a tensor");
                return raise_tensor_error(error);
            }
            tensor_storage_ptr values;
            tensor_storage_ptr indices;
            std::size_t dim = 0;
            if (args.size() == 2) {
                if (k > storage->count()) {
                    error.set("tensor.invalid_value",
                              "top_k count exceeds the tensor size");
                    return raise_tensor_error(error);
                }
                if (!tensor_sort_flat(storage, true, &values, &indices,
                                      &error))
                    return raise_tensor_error(error);
                dim = 0;
            } else {
                if (!nonnegative_int_arg(args[2], "top_k dimension", dim,
                                         error))
                    return raise_tensor_error(error);
                if (dim >= storage->rank()) {
                    error.set("tensor.index",
                              "top_k dimension out of range");
                    return raise_tensor_error(error);
                }
                if (k > storage->shape[dim]) {
                    error.set("tensor.invalid_value",
                              "top_k count exceeds the axis size");
                    return raise_tensor_error(error);
                }
                if (!tensor_sort_axis(storage, dim, true, &values, &indices,
                                      &error))
                    return raise_tensor_error(error);
            }
            tensor_storage_ptr value_slice =
                tensor_slice_view(values, dim, 0, k, &error);
            tensor_storage_ptr index_slice =
                tensor_slice_view(indices, dim, 0, k, &error);
            if (!value_slice || !index_slice)
                return raise_tensor_error(error);
            struct list_value_t *out = newlistval();
            out->payload->items.push_back(
                newtensorval(std::move(value_slice)));
            out->payload->items.push_back(
                newtensorval(std::move(index_slice)));
            return (struct value_t *)out;
        }
        case B_tensor_from_raw_bytes: {
            if (!check_arity_range(functype, args.size(), 2, 3))
                return NULL;
            if (!args[0] || args[0]->type != T_bytes) {
                yyerror("%s expects bytes, got %s",
                        tensor_builtin_name(functype),
                        typename_of(args[0]));
                return NULL;
            }
            std::vector<std::size_t> shape;
            if (!shape_arg(args[1], shape, error))
                return raise_tensor_error(error);
            tensor_dtype dtype = TENSOR_F64;
            if (!optional_dtype(args, 2, dtype, error))
                return raise_tensor_error(error);
            const std::string &bytes =
                ((struct bytes_value_t *)args[0])->value;
            tensor_storage_ptr storage;
            if (!tensor_from_raw_bytes(bytes, shape, dtype, &storage, &error))
                return raise_tensor_error(error);
            return newtensorval(std::move(storage));
        }
        case B_tensor_to_raw_bytes: {
            if (!check_arity(functype, args.size(), 1))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            std::string bytes;
            if (!tensor_to_raw_bytes(tensor_storage_of(value), &bytes, &error))
                return raise_tensor_error(error);
            return newbytesval(std::move(bytes));
        }
        case B_tensor_eq:
        case B_tensor_ne:
        case B_tensor_lt:
        case B_tensor_le:
        case B_tensor_gt:
        case B_tensor_ge: {
            if (!check_arity(functype, args.size(), 2))
                return NULL;
            struct tensor_value_t *left =
                require_tensor(functype, args[0]);
            struct tensor_value_t *right =
                require_tensor(functype, args[1]);
            if (!left || !right)
                return NULL;
            tensor_compare_op op = TENSOR_CMP_EQ;
            if (functype == B_tensor_ne)
                op = TENSOR_CMP_NE;
            else if (functype == B_tensor_lt)
                op = TENSOR_CMP_LT;
            else if (functype == B_tensor_le)
                op = TENSOR_CMP_LE;
            else if (functype == B_tensor_gt)
                op = TENSOR_CMP_GT;
            else if (functype == B_tensor_ge)
                op = TENSOR_CMP_GE;
            tensor_storage_ptr result;
            if (!tensor_compare(tensor_storage_of(left),
                                tensor_storage_of(right), op, &result, &error))
                return raise_tensor_error(error);
            return newtensorval(std::move(result));
        }
        case B_tensor_logical_and:
        case B_tensor_logical_or: {
            if (!check_arity(functype, args.size(), 2))
                return NULL;
            struct tensor_value_t *left =
                require_tensor(functype, args[0]);
            struct tensor_value_t *right =
                require_tensor(functype, args[1]);
            if (!left || !right)
                return NULL;
            tensor_logical_binary_op op = functype == B_tensor_logical_and
                                              ? TENSOR_LOGICAL_AND
                                              : TENSOR_LOGICAL_OR;
            tensor_storage_ptr result;
            if (!tensor_logical_binary(tensor_storage_of(left),
                                       tensor_storage_of(right), op, &result,
                                       &error))
                return raise_tensor_error(error);
            return newtensorval(std::move(result));
        }
        case B_tensor_logical_not: {
            if (!check_arity(functype, args.size(), 1))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            tensor_storage_ptr result;
            if (!tensor_logical_not(tensor_storage_of(value), &result,
                                    &error))
                return raise_tensor_error(error);
            return newtensorval(std::move(result));
        }
        case B_tensor_isnan:
        case B_tensor_isinf:
        case B_tensor_isfinite: {
            if (!check_arity(functype, args.size(), 1))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            tensor_fp_check_op op = TENSOR_FP_ISNAN;
            if (functype == B_tensor_isinf)
                op = TENSOR_FP_ISINF;
            else if (functype == B_tensor_isfinite)
                op = TENSOR_FP_ISFINITE;
            tensor_storage_ptr result;
            if (!tensor_fp_check(tensor_storage_of(value), op, &result,
                                 &error))
                return raise_tensor_error(error);
            return newtensorval(std::move(result));
        }
        case B_tensor_floor:
        case B_tensor_ceil:
        case B_tensor_round:
        case B_tensor_trunc:
        case B_tensor_sign:
        case B_tensor_reciprocal:
        case B_tensor_rsqrt:
        case B_tensor_exp2:
        case B_tensor_log2:
        case B_tensor_log10: {
            if (!check_arity(functype, args.size(), 1))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            tensor_math_unary_op op = TENSOR_MATH_FLOOR;
            if (functype == B_tensor_ceil)
                op = TENSOR_MATH_CEIL;
            else if (functype == B_tensor_round)
                op = TENSOR_MATH_ROUND;
            else if (functype == B_tensor_trunc)
                op = TENSOR_MATH_TRUNC;
            else if (functype == B_tensor_sign)
                op = TENSOR_MATH_SIGN;
            else if (functype == B_tensor_reciprocal)
                op = TENSOR_MATH_RECIPROCAL;
            else if (functype == B_tensor_rsqrt)
                op = TENSOR_MATH_RSQRT;
            else if (functype == B_tensor_exp2)
                op = TENSOR_MATH_EXP2;
            else if (functype == B_tensor_log2)
                op = TENSOR_MATH_LOG2;
            else if (functype == B_tensor_log10)
                op = TENSOR_MATH_LOG10;
            tensor_storage_ptr result;
            if (!tensor_math_unary(tensor_storage_of(value), op, &result,
                                   &error))
                return raise_tensor_error(error);
            return newtensorval(std::move(result));
        }
        case B_tensor_minimum:
        case B_tensor_maximum:
        case B_tensor_fmod:
        case B_tensor_remainder: {
            if (!check_arity(functype, args.size(), 2))
                return NULL;
            struct tensor_value_t *left =
                require_tensor(functype, args[0]);
            struct tensor_value_t *right =
                require_tensor(functype, args[1]);
            if (!left || !right)
                return NULL;
            tensor_math_binary_op op = TENSOR_MATH_MINIMUM;
            if (functype == B_tensor_maximum)
                op = TENSOR_MATH_MAXIMUM;
            else if (functype == B_tensor_fmod)
                op = TENSOR_MATH_FMOD;
            else if (functype == B_tensor_remainder)
                op = TENSOR_MATH_REMAINDER;
            tensor_storage_ptr result;
            if (!tensor_math_binary(tensor_storage_of(left),
                                    tensor_storage_of(right), op, &result,
                                    &error))
                return raise_tensor_error(error);
            return newtensorval(std::move(result));
        }
        case B_tensor_pad: {
            if (!check_arity_range(functype, args.size(), 2, 4))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            const tensor_storage_ptr &storage = tensor_storage_of(value);
            if (!storage) {
                error.set("tensor.shape", "pad requires a tensor");
                return raise_tensor_error(error);
            }
            std::vector<std::pair<std::size_t, std::size_t>> pads;
            if (!parse_pad_spec(args[1], storage->rank(), pads, error))
                return raise_tensor_error(error);
            tensor_pad_mode mode = TENSOR_PAD_CONSTANT;
            double fill = 0.0;
            if (args.size() >= 3) {
                if (!args[2] || args[2]->type != T_string) {
                    yyerror("%s expects mode to be a string",
                            tensor_builtin_name(functype));
                    return NULL;
                }
                const char *mode_text =
                    ((struct string_value_t *)args[2])->value;
                if (std::strcmp(mode_text, "constant") == 0) {
                    mode = TENSOR_PAD_CONSTANT;
                } else if (std::strcmp(mode_text, "reflect") == 0) {
                    mode = TENSOR_PAD_REFLECT;
                } else if (std::strcmp(mode_text, "replicate") == 0) {
                    mode = TENSOR_PAD_REPLICATE;
                } else {
                    error.set("tensor.invalid_value",
                              std::string("unknown pad mode: ") + mode_text);
                    return raise_tensor_error(error);
                }
            }
            if (args.size() == 4) {
                if (!is_numeric(args[3])) {
                    yyerror("%s expects a numeric pad value",
                            tensor_builtin_name(functype));
                    return NULL;
                }
                fill = as_double(args[3]);
            }
            tensor_storage_ptr result;
            if (!tensor_pad(storage, pads, mode, fill, &result, &error))
                return raise_tensor_error(error);
            return newtensorval(std::move(result));
        }
        case B_tensor_flip: {
            if (!check_arity(functype, args.size(), 2))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            std::vector<std::size_t> dims;
            if (!nonnegative_int_list_arg(args[1], "flip dims", dims, error))
                return raise_tensor_error(error);
            tensor_storage_ptr result;
            if (!tensor_flip(tensor_storage_of(value), dims, &result, &error))
                return raise_tensor_error(error);
            return newtensorval(std::move(result));
        }
        case B_tensor_roll: {
            if (!check_arity(functype, args.size(), 3))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            std::int64_t shift = 0;
            std::size_t dim = 0;
            if (!int64_arg(args[1], "roll shift", shift, error) ||
                !nonnegative_int_arg(args[2], "roll dimension", dim, error))
                return raise_tensor_error(error);
            tensor_storage_ptr result;
            if (!tensor_roll(tensor_storage_of(value), shift, dim, &result,
                             &error))
                return raise_tensor_error(error);
            return newtensorval(std::move(result));
        }
        case B_tensor_tile: {
            if (!check_arity(functype, args.size(), 2))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            std::vector<std::size_t> reps;
            if (!nonnegative_int_list_arg(args[1], "tile reps", reps, error))
                return raise_tensor_error(error);
            tensor_storage_ptr result;
            if (!tensor_tile(tensor_storage_of(value), reps, &result, &error))
                return raise_tensor_error(error);
            return newtensorval(std::move(result));
        }
        case B_tensor_stack: {
            if (!check_arity_range(functype, args.size(), 1, 2))
                return NULL;
            if (!args[0] || args[0]->type != T_list) {
                yyerror("%s expects a list of tensors",
                        tensor_builtin_name(functype));
                return NULL;
            }
            const auto &items = ((struct list_value_t *)args[0])->payload->items;
            if (items.empty()) {
                error.set("tensor.shape",
                          "stack requires at least one tensor");
                return raise_tensor_error(error);
            }
            std::vector<tensor_storage_ptr> inputs;
            inputs.reserve(items.size());
            for (struct value_t *item : items) {
                if (!item || item->type != T_tensor) {
                    yyerror("%s inputs must be tensors",
                            tensor_builtin_name(functype));
                    return NULL;
                }
                inputs.push_back(tensor_storage_of(
                    (struct tensor_value_t *)item));
            }
            std::size_t dim = 0;
            if (args.size() == 2 &&
                !nonnegative_int_arg(args[1], "stack dimension", dim, error))
                return raise_tensor_error(error);
            tensor_storage_ptr result;
            if (!tensor_stack(inputs, dim, &result, &error))
                return raise_tensor_error(error);
            return newtensorval(std::move(result));
        }
        case B_tensor_unbind: {
            if (!check_arity_range(functype, args.size(), 1, 2))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            std::size_t dim = 0;
            if (args.size() == 2 &&
                !nonnegative_int_arg(args[1], "unbind dimension", dim, error))
                return raise_tensor_error(error);
            std::vector<tensor_storage_ptr> views;
            if (!tensor_unbind(tensor_storage_of(value), dim, &views, &error))
                return raise_tensor_error(error);
            struct list_value_t *list = newlistval();
            for (tensor_storage_ptr &view : views)
                list->payload->items.push_back(
                    newtensorval(std::move(view)));
            return (struct value_t *)list;
        }
        case B_tensor_nonzero: {
            if (!check_arity(functype, args.size(), 1))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            tensor_storage_ptr result;
            if (!tensor_nonzero(tensor_storage_of(value), &result, &error))
                return raise_tensor_error(error);
            return newtensorval(std::move(result));
        }
        case B_tensor_masked_select: {
            if (!check_arity(functype, args.size(), 2))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            struct tensor_value_t *mask = require_tensor(functype, args[1]);
            if (!value || !mask)
                return NULL;
            tensor_storage_ptr result;
            if (!tensor_masked_select(tensor_storage_of(value),
                                      tensor_storage_of(mask), &result,
                                      &error))
                return raise_tensor_error(error);
            return newtensorval(std::move(result));
        }
        case B_tensor_scatter:
        case B_tensor_scatter_add:
        case B_tensor_index_put: {
            const std::size_t max_arity =
                functype == B_tensor_scatter ? 4u : 3u;
            if (!check_arity_range(functype, args.size(), 3, max_arity))
                return NULL;
            struct tensor_value_t *base = require_tensor(functype, args[0]);
            struct tensor_value_t *indices =
                require_tensor(functype, args[1]);
            struct tensor_value_t *values = require_tensor(functype, args[2]);
            if (!base || !indices || !values)
                return NULL;
            bool add = functype == B_tensor_scatter_add;
            if (functype == B_tensor_scatter && args.size() == 4) {
                if (!args[3] || args[3]->type != T_string) {
                    yyerror("%s expects mode to be a string",
                            tensor_builtin_name(functype));
                    return NULL;
                }
                const char *mode =
                    ((struct string_value_t *)args[3])->value;
                if (std::strcmp(mode, "overwrite") == 0) {
                    add = false;
                } else if (std::strcmp(mode, "add") == 0) {
                    add = true;
                } else {
                    error.set("tensor.invalid_value",
                              std::string("unknown scatter mode: ") + mode);
                    return raise_tensor_error(error);
                }
            }
            tensor_storage_ptr result;
            if (!tensor_index_put(tensor_storage_of(base),
                                  tensor_storage_of(indices),
                                  tensor_storage_of(values), add, &result,
                                  &error))
                return raise_tensor_error(error);
            return newtensorval(std::move(result));
        }
        case B_tensor_unique: {
            if (!check_arity(functype, args.size(), 1))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            tensor_storage_ptr result;
            if (!tensor_unique(tensor_storage_of(value), &result, &error))
                return raise_tensor_error(error);
            return newtensorval(std::move(result));
        }
        case B_tensor_searchsorted: {
            if (!check_arity(functype, args.size(), 2))
                return NULL;
            struct tensor_value_t *sorted = require_tensor(functype, args[0]);
            struct tensor_value_t *values = require_tensor(functype, args[1]);
            if (!sorted || !values)
                return NULL;
            tensor_storage_ptr result;
            if (!tensor_searchsorted(tensor_storage_of(sorted),
                                     tensor_storage_of(values), &result,
                                     &error))
                return raise_tensor_error(error);
            return newtensorval(std::move(result));
        }
        case B_tensor_any:
        case B_tensor_all:
        case B_tensor_prod:
        case B_tensor_count_nonzero: {
            if (!check_arity_range(functype, args.size(), 1, 3))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            bool has_dim = args.size() >= 2;
            std::size_t dim = 0;
            bool keepdim = false;
            if (has_dim &&
                !nonnegative_int_arg(args[1], "reduction dimension", dim,
                                     error))
                return raise_tensor_error(error);
            if (args.size() == 3 &&
                !optional_bool(args, 2, keepdim, error))
                return raise_tensor_error(error);
            tensor_extra_reduce_op op = TENSOR_EXTRA_ANY;
            if (functype == B_tensor_all)
                op = TENSOR_EXTRA_ALL;
            else if (functype == B_tensor_prod)
                op = TENSOR_EXTRA_PROD;
            else if (functype == B_tensor_count_nonzero)
                op = TENSOR_EXTRA_COUNT_NONZERO;
            tensor_number scalar;
            tensor_storage_ptr result;
            if (!tensor_reduce_extra(tensor_storage_of(value), op,
                                     has_dim ? static_cast<int>(dim) : -1,
                                     keepdim, has_dim ? nullptr : &scalar,
                                     has_dim ? &result : nullptr, &error))
                return raise_tensor_error(error);
            if (has_dim)
                return newtensorval(std::move(result));
            if (op == TENSOR_EXTRA_ANY || op == TENSOR_EXTRA_ALL)
                return newboolval(scalar.integer != 0);
            if (op == TENSOR_EXTRA_COUNT_NONZERO)
                return newintval(static_cast<long long>(scalar.integer));
            if (scalar.is_int)
                return newintval(static_cast<long long>(scalar.integer));
            return newfloatval(scalar.real);
        }
        default:
            yyerror("unknown built-in function %d", functype);
            return NULL;
    }
}
