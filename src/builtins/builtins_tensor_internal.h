#ifndef SKI_BUILTINS_TENSOR_INTERNAL_H
#define SKI_BUILTINS_TENSOR_INTERNAL_H

#include "builtins_internal.h"
#include "tensor.h"
#include "value_ops.h"

#include <vector>
#include "control_runtime.h"

const char *tensor_builtin_name(int functype);

struct value_t *call_tensor_storage_builtin(
    int functype, const std::vector<struct value_t *> &args);
struct value_t *call_tensor_ops_builtin(
    int functype, const std::vector<struct value_t *> &args);
struct value_t *call_tensor_core_builtin(
    int functype, const std::vector<struct value_t *> &args);

namespace tensor_builtin {

inline const char *tensor_dtype_variant_name(tensor_dtype dtype) {
    switch (dtype) {
        case TENSOR_F32: return "F32";
        case TENSOR_F64: return "F64";
        case TENSOR_I32: return "I32";
        case TENSOR_I64: return "I64";
        case TENSOR_C64: return "C64";
        case TENSOR_C128: return "C128";
        case TENSOR_I8: return "I8";
        case TENSOR_F16: return "F16";
        case TENSOR_BF16: return "BF16";
        case TENSOR_I16: return "I16";
        case TENSOR_U8: return "U8";
        case TENSOR_U16: return "U16";
        case TENSOR_U32: return "U32";
    }
    return "F64";
}

inline bool tensor_dtype_from_variant_name(const std::string &name,
                                           tensor_dtype &dtype) {
    if (name == "F32") dtype = TENSOR_F32;
    else if (name == "F64") dtype = TENSOR_F64;
    else if (name == "I32") dtype = TENSOR_I32;
    else if (name == "I64") dtype = TENSOR_I64;
    else if (name == "C64") dtype = TENSOR_C64;
    else if (name == "C128") dtype = TENSOR_C128;
    else if (name == "I8") dtype = TENSOR_I8;
    else if (name == "F16") dtype = TENSOR_F16;
    else if (name == "BF16") dtype = TENSOR_BF16;
    else if (name == "I16") dtype = TENSOR_I16;
    else if (name == "U8") dtype = TENSOR_U8;
    else if (name == "U16") dtype = TENSOR_U16;
    else if (name == "U32") dtype = TENSOR_U32;
    else return false;
    return true;
}

inline bool tensor_dtype_enum_arg(struct value_t *value, tensor_dtype &dtype,
                                  tensor_error &error) {
    int variant = -1;
    if (!builtin_enum_arg(value, "std.tensor", "DType", variant)) {
        error.set("tensor.dtype_mismatch",
                  "dtype must be std.tensor.DType");
        return false;
    }
    const std::string &name =
        ((enum_value_t *)value)->def->variants[(size_t)variant].name;
    if (!tensor_dtype_from_variant_name(name, dtype)) {
        error.set("tensor.unsupported_dtype",
                  std::string("unsupported tensor dtype: ") + name);
        return false;
    }
    return true;
}

inline struct value_t *new_tensor_dtype_value(tensor_dtype dtype) {
    return builtin_enum_value("std.tensor", "DType",
                              tensor_dtype_variant_name(dtype));
}

inline struct value_t *new_tensor_dtype_from_string(const char *text) {
    tensor_dtype dtype = TENSOR_F64;
    if (!text || !tensor_dtype_parse(text, &dtype))
        return NULL;
    return new_tensor_dtype_value(dtype);
}

inline struct value_t *raise_tensor_error(const tensor_error &error) {
    if (runtime_interrupted())
        return NULL;
    eval_raise(newerrorval(error.failed() ? error.kind : "tensor.error",
                           error.failed() ? error.message
                                          : "tensor operation failed"));
    return NULL;
}

inline bool check_arity(int functype, std::size_t actual,
                        std::size_t expected) {
    if (actual == expected)
        return true;
    yyerror("%s expects %d argument(s), got %d", tensor_builtin_name(functype),
            (int)expected, (int)actual);
    return false;
}

inline bool check_arity_range(int functype, std::size_t actual,
                              std::size_t minimum, std::size_t maximum) {
    if (actual >= minimum && actual <= maximum)
        return true;
    yyerror("%s expects %d to %d arguments, got %d",
            tensor_builtin_name(functype), (int)minimum, (int)maximum,
            (int)actual);
    return false;
}

inline struct tensor_value_t *require_tensor(int functype,
                                            struct value_t *value) {
    if (value && value->type == T_tensor)
        return (struct tensor_value_t *)value;
    yyerror("%s expects a tensor, got %s", tensor_builtin_name(functype),
            typename_of(value));
    return NULL;
}

inline const tensor_storage_ptr &tensor_storage_of(
    struct tensor_value_t *value) {
    static const tensor_storage_ptr empty;
    return value ? value->value.read() : empty;
}

} // namespace tensor_builtin

#endif
