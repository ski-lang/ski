#include "builtins_tensor_internal.h"
#include "tensor_backend.h"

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
        shape.push_back(
            (std::size_t)((struct int_value_t *)item)->value);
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

bool dtype_arg(struct value_t *value, tensor_dtype &dtype,
               tensor_error &error) {
    return tensor_dtype_enum_arg(value, dtype, error);
}

/* Reads one complex leaf as (real, imag).  Accepted forms are a number or a
 * struct with numeric `re` / `im` fields (std.complex.Complex). */
bool read_complex_leaf(struct value_t *value, double &re, double &im,
                       tensor_error &error) {
    re = 0.0;
    im = 0.0;
    if (is_numeric(value)) {
        re = as_double(value);
        return true;
    }
    if (value && value->type == T_struct) {
        struct struct_value_t *sv = (struct struct_value_t *)value;
        if (sv->def && sv->payload) {
            int re_index = -1;
            int im_index = -1;
            for (std::size_t i = 0; i < sv->def->fields.size(); ++i) {
                if (sv->def->fields[i].name == "re")
                    re_index = (int)i;
                else if (sv->def->fields[i].name == "im")
                    im_index = (int)i;
            }
            if (re_index >= 0 && im_index >= 0 &&
                (std::size_t)re_index < sv->payload->fields.size() &&
                (std::size_t)im_index < sv->payload->fields.size() &&
                is_numeric(sv->payload->fields[(std::size_t)re_index]) &&
                is_numeric(sv->payload->fields[(std::size_t)im_index])) {
                re = as_double(sv->payload->fields[(std::size_t)re_index]);
                im = as_double(sv->payload->fields[(std::size_t)im_index]);
                return true;
            }
        }
    }
    error.set("tensor.dtype_mismatch",
              "complex values must be numbers or Complex structs");
    return false;
}

bool flatten_list(struct value_t *value, std::size_t depth,
                  std::vector<std::size_t> &shape,
                  std::vector<struct value_t *> &values,
                  tensor_error &error, bool allow_complex = false) {
    if (value && value->type == T_list) {
        if (depth >= kMaxTensorRank) {
            error.set("tensor.rank",
                      "tensor rank exceeds " +
                          std::to_string(kMaxTensorRank));
            return false;
        }
        const auto &items = ((struct list_value_t *)value)->payload->items;
        if (depth == shape.size()) {
            shape.push_back(items.size());
        } else if (shape[depth] != items.size()) {
            error.set("tensor.shape_mismatch",
                      "nested list must be rectangular");
            return false;
        }
        for (struct value_t *item : items) {
            if (!flatten_list(item, depth + 1, shape, values, error,
                              allow_complex))
                return false;
        }
        return true;
    }
    if (depth != shape.size()) {
        error.set("tensor.shape_mismatch",
                  "nested list must be rectangular");
        return false;
    }
    if (!is_numeric(value)) {
        if (!allow_complex) {
            error.set("tensor.dtype_mismatch",
                      "numeric values are required");
            return false;
        }
        double re = 0.0;
        double im = 0.0;
        if (!read_complex_leaf(value, re, im, error))
            return false;
    }
    values.push_back(value);
    return true;
}

bool write_element(tensor_storage &storage, std::size_t index,
                   struct value_t *value, tensor_error &error) {
    if (value && value->type == T_int)
        return tensor_write_int64(
            storage, index, (std::int64_t)((struct int_value_t *)value)->value,
            &error);
    return tensor_write_double(storage, index, as_double(value), &error);
}

bool tensor_integer_dtype(tensor_dtype dtype) {
    return dtype == TENSOR_I8 || dtype == TENSOR_I16 ||
           dtype == TENSOR_I32 || dtype == TENSOR_I64;
}

bool read_tensor_integer(const tensor_storage &storage, std::size_t index,
                         std::int64_t &out) {
    if (!tensor_integer_dtype(storage.dtype))
        return false;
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
        case TENSOR_I64: {
            std::int64_t value = 0;
            std::memcpy(&value, p, sizeof(value));
            out = value;
            return true;
        }
        default:
            return false;
    }
}

struct numeric_values {
    tensor_storage_ptr storage;
    std::vector<struct value_t *> items;
    std::vector<std::size_t> shape;
};

std::size_t numeric_values_count(const numeric_values &values) {
    return values.storage ? values.storage->count() : values.items.size();
}

bool collect_numeric_values(struct value_t *value, numeric_values &values,
                            tensor_error &error,
                            bool allow_complex = false) {
    if (value && value->type == T_tensor) {
        const tensor_storage_ptr &storage =
            tensor_storage_of((struct tensor_value_t *)value);
        if (!storage) {
            error.set("tensor.shape", "cannot read an empty tensor");
            return false;
        }
        if (tensor_dtype_is_complex(storage->dtype) && !allow_complex) {
            error.set("tensor.unsupported_dtype",
                      "batch tensor updates require real values");
            return false;
        }
        values.storage = storage;
        values.shape = storage->shape;
        return true;
    }
    if (value && value->type == T_list) {
        return flatten_list(value, 0, values.shape, values.items, error,
                            allow_complex);
    }
    error.set("tensor.dtype_mismatch", "values must be a list or tensor");
    return false;
}

bool collect_indices(struct value_t *value, const char *what,
                     std::vector<std::size_t> &indices,
                     tensor_error &error) {
    indices.clear();
    if (value && value->type == T_list) {
        const auto &items = ((struct list_value_t *)value)->payload->items;
        indices.reserve(items.size());
        for (struct value_t *item : items) {
            if (!item || item->type != T_int) {
                error.set("tensor.dtype_mismatch",
                          std::string(what) + " must contain integers");
                return false;
            }
            const long long raw = ((struct int_value_t *)item)->value;
            if (raw < 0) {
                error.set("tensor.index",
                          std::string(what) +
                              " must contain non-negative integers");
                return false;
            }
            indices.push_back((std::size_t)raw);
        }
        return true;
    }
    if (value && value->type == T_tensor) {
        const tensor_storage_ptr &storage =
            tensor_storage_of((struct tensor_value_t *)value);
        if (!storage) {
            error.set("tensor.shape", "cannot read an empty tensor");
            return false;
        }
        if (storage->rank() != 1) {
            error.set("tensor.rank", std::string(what) + " must be rank 1");
            return false;
        }
        if (!tensor_integer_dtype(storage->dtype)) {
            error.set("tensor.dtype_mismatch",
                      std::string(what) + " must use an integer dtype");
            return false;
        }
        indices.reserve(storage->count());
        for (std::size_t i = 0; i < storage->count(); ++i) {
            std::int64_t raw = 0;
            if (!read_tensor_integer(*storage, i, raw)) {
                error.set("tensor.index", "invalid tensor index value");
                return false;
            }
            if (raw < 0) {
                error.set("tensor.index",
                          std::string(what) +
                              " must contain non-negative integers");
                return false;
            }
            indices.push_back((std::size_t)raw);
        }
        return true;
    }
    error.set("tensor.dtype_mismatch",
              std::string(what) + " must be a list or integer tensor");
    return false;
}

bool coordinate_arg(struct value_t *value, std::size_t rank,
                    std::vector<std::size_t> &coordinate,
                    tensor_error &error) {
    if (!value || value->type != T_list) {
        error.set("tensor.dtype_mismatch",
                  "coordinates must be a list of integers");
        return false;
    }
    const auto &items = ((struct list_value_t *)value)->payload->items;
    if (items.size() != rank) {
        error.set("tensor.rank",
                  "coordinate length must equal tensor rank");
        return false;
    }
    coordinate.clear();
    coordinate.reserve(items.size());
    for (struct value_t *item : items) {
        if (!item || item->type != T_int) {
            error.set("tensor.dtype_mismatch",
                      "coordinates must contain integers");
            return false;
        }
        const long long raw = ((struct int_value_t *)item)->value;
        if (raw < 0) {
            error.set("tensor.index",
                      "coordinates must be non-negative");
            return false;
        }
        coordinate.push_back((std::size_t)raw);
    }
    return true;
}

bool coordinate_to_flat(const tensor_storage &storage,
                        const std::vector<std::size_t> &coordinate,
                        std::size_t &flat, tensor_error &error) {
    if (coordinate.size() != storage.rank()) {
        error.set("tensor.rank",
                  "coordinate length must equal tensor rank");
        return false;
    }
    std::size_t index = 0;
    for (std::size_t dim = 0; dim < storage.rank(); ++dim) {
        if (coordinate[dim] >= storage.shape[dim]) {
            error.set("tensor.index", "coordinate out of range");
            return false;
        }
        index = index * storage.shape[dim] + coordinate[dim];
    }
    flat = index;
    return true;
}

bool write_numeric_value(tensor_storage &target, std::size_t index,
                         const numeric_values &values,
                         std::size_t value_index, tensor_error &error) {
    if (tensor_dtype_is_complex(target.dtype)) {
        double re = 0.0;
        double im = 0.0;
        if (values.storage) {
            if (!tensor_read_pair(*values.storage, value_index, &re, &im)) {
                error.set("tensor.index", "invalid tensor value index");
                return false;
            }
        } else if (value_index >= values.items.size() ||
                   !read_complex_leaf(values.items[value_index], re, im,
                                      error)) {
            if (!error.failed())
                error.set("tensor.shape_mismatch",
                          "tensor update value is missing");
            return false;
        }
        return tensor_write_pair(target, index, re, im, &error);
    }
    if (values.storage) {
        if (tensor_integer_dtype(values.storage->dtype)) {
            std::int64_t raw = 0;
            if (!read_tensor_integer(*values.storage, value_index, raw)) {
                error.set("tensor.index", "invalid tensor value index");
                return false;
            }
            return tensor_write_int64(target, index, raw, &error);
        }
        return tensor_write_double(
            target, index,
            tensor_read_double(*values.storage, value_index), &error);
    }
    if (value_index >= values.items.size()) {
        error.set("tensor.shape_mismatch", "tensor update value is missing");
        return false;
    }
    return write_element(target, index, values.items[value_index], error);
}

bool shapes_equal(const std::vector<std::size_t> &a,
                  const std::vector<std::size_t> &b) {
    return a == b;
}

struct value_t *number_at(const tensor_storage &storage, std::size_t index) {
    std::size_t offset = 0;
    if (!storage.flat_byte_offset(index, &offset))
        return newfloatval(0.0);
    const unsigned char *p = storage.host_bytes() + offset;
    switch (storage.dtype) {
        case TENSOR_F32: {
            float value = 0.0f;
            std::memcpy(&value, p, sizeof(value));
            return newfloatval((double)value);
        }
        case TENSOR_F64: {
            double value = 0.0;
            std::memcpy(&value, p, sizeof(value));
            return newfloatval(value);
        }
        case TENSOR_I8: {
            std::int8_t value = 0;
            std::memcpy(&value, p, sizeof(value));
            return newintval((long long)value);
        }
        case TENSOR_U8: {
            std::uint8_t value = 0;
            std::memcpy(&value, p, sizeof(value));
            return newintval((long long)value);
        }
        case TENSOR_U16: {
            std::uint16_t value = 0;
            std::memcpy(&value, p, sizeof(value));
            return newintval((long long)value);
        }
        case TENSOR_U32: {
            std::uint32_t value = 0;
            std::memcpy(&value, p, sizeof(value));
            return newintval((long long)value);
        }
        case TENSOR_I16: {
            std::int16_t value = 0;
            std::memcpy(&value, p, sizeof(value));
            return newintval((long long)value);
        }
        case TENSOR_I32: {
            std::int32_t value = 0;
            std::memcpy(&value, p, sizeof(value));
            return newintval((long long)value);
        }
        case TENSOR_I64: {
            std::int64_t value = 0;
            std::memcpy(&value, p, sizeof(value));
            return newintval((long long)value);
        }
        case TENSOR_C64: {
            float pair[2] = {0.0f, 0.0f};
            std::memcpy(pair, p, sizeof(pair));
            return newfloatval((double)pair[0]);
        }
        case TENSOR_C128: {
            double pair[2] = {0.0, 0.0};
            std::memcpy(pair, p, sizeof(pair));
            return newfloatval(pair[0]);
        }
        case TENSOR_F16:
        case TENSOR_BF16:
            return newfloatval(tensor_read_double(storage, index));
    }
    return newfloatval(0.0);
}

struct value_t *tensor_from_storage(const tensor_storage_ptr &storage,
                                    tensor_error &error) {
    if (!storage)
        return raise_tensor_error(error);
    return newtensorval(storage);
}

bool optional_dtype(const std::vector<struct value_t *> &args,
                    std::size_t index, tensor_dtype &dtype,
                    tensor_error &error) {
    if (args.size() <= index)
        return true;
    return dtype_arg(args[index], dtype, error);
}

bool resolve_available_device(const char *text, tensor_device_id &device,
                              tensor_error &error) {
    if (!text) {
        error.set("tensor.invalid_device", "device must be a string");
        return false;
    }
    tensor_device_id parsed;
    if (!tensor_device_parse(text, true, &parsed, &error))
        return false;
    if (!tensor_device_is_cpu(parsed) && parsed.index < 0) {
        const std::vector<std::string> available = tensor_available_devices();
        bool found = false;
        for (const std::string &name : available) {
            tensor_device_id candidate;
            tensor_error ignored;
            if (!tensor_device_parse(name, false, &candidate, &ignored))
                continue;
            if (!tensor_device_is_cpu(candidate) &&
                candidate.provider == parsed.provider) {
                parsed = candidate;
                found = true;
                break;
            }
        }
        if (!found) {
            tensor_device_id probe = parsed;
            probe.index = 0;
            bool provider_available = false;
            std::string reason;
            tensor_device_is_available(probe, &provider_available, &reason);
            error.set("tensor.device_unavailable",
                      "no available " + parsed.provider + " device" +
                          (reason.empty() ? std::string() : " (" + reason + ")"));
            return false;
        }
    }
    std::string reason;
    bool available = false;
    tensor_device_is_available(parsed, &available, &reason);
    if (!available) {
        error.set("tensor.device_unavailable",
                  "tensor device " + tensor_device_name(parsed) +
                      " is unavailable" +
                      (reason.empty() ? std::string() : ": " + reason));
        return false;
    }
    device = parsed;
    return true;
}

bool optional_device(const std::vector<struct value_t *> &args,
                     std::size_t index, tensor_device_id &device,
                     tensor_error &error) {
    device = tensor_device_id{};
    if (args.size() <= index)
        return true;
    if (!args[index] || args[index]->type != T_string)
        return false;
    return resolve_available_device(
        ((struct string_value_t *)args[index])->value, device, error);
}

} // namespace

namespace {

/*
 * Shared set_slice implementation.  The in-place form writes into the
 * existing storage when the receiver is the only owner (same convention as
 * the other in-place container methods) so preallocated buffers can be
 * updated without copying the whole tensor.
 */
value_t *set_slice_value(const std::vector<value_t *> &args,
                         tensor_error &error, bool in_place) {
    struct tensor_value_t *value = require_tensor(B_tensor_set_slice, args[0]);
    if (!value)
        return NULL;
    if (in_place && value->readonly) {
        yyerror("cannot modify a read-only tensor");
        return NULL;
    }
    const tensor_storage_ptr &source = tensor_storage_of(value);
    if (!source)
        return raise_tensor_error(error);
    const bool target_complex = tensor_dtype_is_complex(source->dtype);
    std::size_t dim = 0;
    std::size_t start = 0;
    std::size_t stop = 0;
    if (!nonnegative_int_arg(args[1], "set_slice dimension", dim, error) ||
        !nonnegative_int_arg(args[2], "set_slice start", start, error) ||
        !nonnegative_int_arg(args[3], "set_slice stop", stop, error))
        return raise_tensor_error(error);
    if (dim >= source->rank()) {
        error.set("tensor.index", "slice dimension out of range");
        return raise_tensor_error(error);
    }
    if (start > stop || stop > source->shape[dim]) {
        error.set("tensor.index", "slice range is out of bounds");
        return raise_tensor_error(error);
    }
    numeric_values values;
    if (!collect_numeric_values(args[4], values, error, target_complex))
        return raise_tensor_error(error);
    std::vector<std::size_t> slice_shape = source->shape;
    slice_shape[dim] = stop - start;
    bool shape_ok = shapes_equal(values.shape, slice_shape);
    if (!shape_ok && slice_shape[dim] == 1) {
        std::vector<std::size_t> squeezed = slice_shape;
        squeezed.erase(squeezed.begin() + (std::ptrdiff_t)dim);
        shape_ok = shapes_equal(values.shape, squeezed);
    }
    if (!shape_ok) {
        error.set("tensor.shape_mismatch",
                  "set_slice values shape must match the slice");
        return raise_tensor_error(error);
    }
    std::size_t slice_count = 0;
    if (!tensor_numel(slice_shape, &slice_count, &error))
        return raise_tensor_error(error);
    if (numeric_values_count(values) != slice_count) {
        error.set("tensor.shape_mismatch",
                  "set_slice values shape must match the slice");
        return raise_tensor_error(error);
    }
    tensor_storage_ptr storage;
    if (in_place && source.use_count() <= 2 &&
        source->buffer && source->buffer.use_count() == 1 &&
        source->buffer->writable() && source->offset == 0 &&
        source->is_contiguous()) {
        storage = source;
    } else {
        storage = tensor_contiguous_copy(source, &error);
        if (!storage)
            return raise_tensor_error(error);
    }
    std::vector<std::size_t> coord(source->rank(), 0);
    for (std::size_t i = 0; i < slice_count; ++i) {
        std::size_t target = 0;
        for (std::size_t d = 0; d < source->rank(); ++d) {
            std::size_t index = coord[d];
            if (d == dim)
                index += start;
            target = target * source->shape[d] + index;
        }
        if (!write_numeric_value(*storage, target, values, i, error))
            return raise_tensor_error(error);
        for (std::size_t d = coord.size(); d-- > 0;) {
            if (++coord[d] < slice_shape[d])
                break;
            coord[d] = 0;
        }
    }
    return newtensorval(std::move(storage));
}

} // namespace

struct value_t *call_tensor_storage_builtin(
    int functype, const std::vector<struct value_t *> &args) {
    tensor_error error;
    switch (functype) {
        case B_tensor_zeros: {
            if (!check_arity_range(functype, args.size(), 1, 3))
                return NULL;
            std::vector<std::size_t> shape;
            if (!shape_arg(args[0], shape, error))
                return raise_tensor_error(error);
            tensor_dtype dtype = TENSOR_F64;
            if (!optional_dtype(args, 1, dtype, error))
                return raise_tensor_error(error);
            tensor_device_id device;
            if (args.size() > 2 && args[2] &&
                args[2]->type != T_string) {
                yyerror("%s expects device to be a string", tensor_builtin_name(functype));
                return NULL;
            }
            if (!optional_device(args, 2, device, error))
                return raise_tensor_error(error);
            return tensor_from_storage(
                tensor_new_storage(dtype, shape, &error, device), error);
        }
        case B_tensor_full: {
            if (!check_arity_range(functype, args.size(), 2, 4))
                return NULL;
            std::vector<std::size_t> shape;
            if (!shape_arg(args[0], shape, error))
                return raise_tensor_error(error);
            if (!is_numeric(args[1])) {
                yyerror("%s expects a numeric fill value, got %s",
                        tensor_builtin_name(functype), typename_of(args[1]));
                return NULL;
            }
            tensor_dtype dtype = TENSOR_F64;
            if (!optional_dtype(args, 2, dtype, error))
                return raise_tensor_error(error);
            tensor_device_id device;
            if (args.size() > 3 && args[3] &&
                args[3]->type != T_string) {
                yyerror("%s expects device to be a string", tensor_builtin_name(functype));
                return NULL;
            }
            if (!optional_device(args, 3, device, error))
                return raise_tensor_error(error);
            tensor_storage_ptr storage =
                tensor_new_storage(dtype, shape, &error, device);
            if (!storage)
                return raise_tensor_error(error);
            for (std::size_t i = 0; i < storage->count(); ++i) {
                if (!write_element(*storage, i, args[1], error))
                    return raise_tensor_error(error);
            }
            return newtensorval(std::move(storage));
        }
        case B_tensor_from_list: {
            if (!check_arity_range(functype, args.size(), 1, 3))
                return NULL;
            if (!args[0] || args[0]->type != T_list) {
                yyerror("%s expects a list, got %s",
                        tensor_builtin_name(functype), typename_of(args[0]));
                return NULL;
            }
            tensor_dtype dtype = TENSOR_F64;
            if (!optional_dtype(args, 1, dtype, error))
                return raise_tensor_error(error);
            tensor_device_id device;
            if (args.size() > 2 && args[2] &&
                args[2]->type != T_string) {
                yyerror("%s expects device to be a string", tensor_builtin_name(functype));
                return NULL;
            }
            if (!optional_device(args, 2, device, error))
                return raise_tensor_error(error);
            std::vector<std::size_t> shape;
            std::vector<struct value_t *> values;
            if (!flatten_list(args[0], 0, shape, values, error))
                return raise_tensor_error(error);
            tensor_storage_ptr storage =
                tensor_new_storage(dtype, shape, &error, device);
            if (!storage)
                return raise_tensor_error(error);
            for (std::size_t i = 0; i < values.size(); ++i) {
                if (!write_element(*storage, i, values[i], error))
                    return raise_tensor_error(error);
            }
            return newtensorval(std::move(storage));
        }
        case B_tensor_device: {
            if (!check_arity(functype, args.size(), 1))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            const tensor_storage_ptr &storage = tensor_storage_of(value);
            tensor_device_id device =
                storage ? storage->device : tensor_device_id{};
            return newstrval(tensor_device_name(device).c_str());
        }
        case B_tensor_devices: {
            if (!check_arity(functype, args.size(), 0))
                return NULL;
            struct list_value_t *list = newlistval();
            for (const std::string &name : tensor_available_devices())
                list->payload->items.push_back(newstrval(name.c_str()));
            return (struct value_t *)list;
        }
        case B_tensor_to_device: {
            if (!check_arity(functype, args.size(), 2))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            if (!args[1] || args[1]->type != T_string) {
                yyerror("%s expects a device string", tensor_builtin_name(functype));
                return NULL;
            }
            const tensor_storage_ptr &storage = tensor_storage_of(value);
            if (!storage) {
                error.set("tensor.shape", "cannot transfer an empty tensor");
                return raise_tensor_error(error);
            }
            tensor_device_id device;
            if (!resolve_available_device(
                    ((struct string_value_t *)args[1])->value, device, error))
                return raise_tensor_error(error);
            if (tensor_device_name(storage->device) !=
                tensor_device_name(device)) {
                error.set("tensor.device_unavailable",
                          "transfer to " + tensor_device_name(device) +
                              " is not implemented");
                return raise_tensor_error(error);
            }
            return newtensorval(storage);
        }
        case B_tensor_cpu: {
            if (!check_arity(functype, args.size(), 1))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            const tensor_storage_ptr &storage = tensor_storage_of(value);
            if (!storage) {
                error.set("tensor.shape", "cannot transfer an empty tensor");
                return raise_tensor_error(error);
            }
            if (!tensor_device_is_cpu(storage->device)) {
                error.set("tensor.device_unavailable",
                          "transfer to cpu is not implemented");
                return raise_tensor_error(error);
            }
            return newtensorval(storage);
        }
        case B_tensor_synchronize: {
            if (!check_arity(functype, args.size(), 1))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            return newnull();
        }
        case B_tensor_copy: {
            if (!check_arity(functype, args.size(), 1))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            return newtensorval(tensor_storage_of(value));
        }
        case B_tensor_shape: {
            if (!check_arity(functype, args.size(), 1))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            const tensor_storage_ptr &storage = tensor_storage_of(value);
            if (!storage)
                return raise_tensor_error(error);
            struct list_value_t *out = newlistval();
            for (std::size_t dim : storage->shape) {
                if (dim > (std::size_t)std::numeric_limits<long long>::max()) {
                    error.set("tensor.overflow", "shape dimension is too large");
                    freeval((struct value_t *)out);
                    return raise_tensor_error(error);
                }
                out->payload->items.push_back(newintval((long long)dim));
            }
            return (struct value_t *)out;
        }
        case B_tensor_rank: {
            if (!check_arity(functype, args.size(), 1))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            const tensor_storage_ptr &storage = tensor_storage_of(value);
            return newintval(storage ? (long long)storage->rank() : 0);
        }
        case B_tensor_dtype: {
            if (!check_arity(functype, args.size(), 1))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            const tensor_storage_ptr &storage = tensor_storage_of(value);
            if (!storage)
                return new_tensor_dtype_value(TENSOR_F64);
            return new_tensor_dtype_value(storage->dtype);
        }
        case B_tensor_dtype_name: {
            if (!check_arity(functype, args.size(), 1))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            const tensor_storage_ptr &storage = tensor_storage_of(value);
            if (!storage)
                return newstrval("f64");
            return newstrval(tensor_dtype_name(storage->dtype));
        }
        case B_tensor_dtype_from_string: {
            if (!check_arity(functype, args.size(), 1))
                return NULL;
            if (!args[0] || args[0]->type != T_string) {
                yyerror("%s expects a string, got %s",
                        tensor_builtin_name(functype), typename_of(args[0]));
                return NULL;
            }
            struct value_t *result = new_tensor_dtype_from_string(
                ((struct string_value_t *)args[0])->value);
            if (!result)
                yyerror("unsupported tensor dtype: %s",
                        ((struct string_value_t *)args[0])->value);
            return result;
        }
        case B_tensor_strides: {
            if (!check_arity(functype, args.size(), 1))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            const tensor_storage_ptr &storage = tensor_storage_of(value);
            if (!storage)
                return raise_tensor_error(error);
            struct list_value_t *out = newlistval();
            for (std::size_t stride : storage->strides) {
                if (stride >
                    (std::size_t)std::numeric_limits<long long>::max()) {
                    error.set("tensor.overflow", "stride is too large");
                    freeval((struct value_t *)out);
                    return raise_tensor_error(error);
                }
                out->payload->items.push_back(newintval((long long)stride));
            }
            return (struct value_t *)out;
        }
        case B_tensor_numel: {
            if (!check_arity(functype, args.size(), 1))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            const tensor_storage_ptr &storage = tensor_storage_of(value);
            const std::size_t count = storage ? storage->count() : 0;
            if (count > (std::size_t)std::numeric_limits<long long>::max()) {
                error.set("tensor.overflow", "tensor element count is too large");
                return raise_tensor_error(error);
            }
            return newintval((long long)count);
        }
        case B_tensor_is_contiguous: {
            if (!check_arity(functype, args.size(), 1))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            const tensor_storage_ptr &storage = tensor_storage_of(value);
            return newboolval(storage && storage->is_contiguous());
        }
        case B_tensor_get: {
            if (!check_arity(functype, args.size(), 2))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            if (!args[1] || args[1]->type != T_int ||
                ((struct int_value_t *)args[1])->value < 0) {
                error.set("tensor.index",
                          "tensor index must be a non-negative integer");
                return raise_tensor_error(error);
            }
            const tensor_storage_ptr &storage = tensor_storage_of(value);
            if (!storage)
                return raise_tensor_error(error);
            if (tensor_dtype_is_complex(storage->dtype)) {
                error.set("tensor.unsupported_dtype",
                          "tensor.get cannot return a complex scalar; use get_pair");
                return raise_tensor_error(error);
            }
            const unsigned long long index =
                (unsigned long long)((struct int_value_t *)args[1])->value;
            if (index >= storage->count()) {
                error.set("tensor.index", "tensor index out of range");
                return raise_tensor_error(error);
            }
            return number_at(*storage, (std::size_t)index);
        }
        case B_tensor_get_pair: {
            if (!check_arity(functype, args.size(), 2))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            if (!args[1] || args[1]->type != T_int ||
                ((struct int_value_t *)args[1])->value < 0) {
                error.set("tensor.index",
                          "tensor index must be a non-negative integer");
                return raise_tensor_error(error);
            }
            const tensor_storage_ptr &storage = tensor_storage_of(value);
            if (!storage)
                return raise_tensor_error(error);
            const unsigned long long index =
                (unsigned long long)((struct int_value_t *)args[1])->value;
            if (index >= storage->count()) {
                error.set("tensor.index", "tensor index out of range");
                return raise_tensor_error(error);
            }
            double re = 0.0;
            double im = 0.0;
            if (!tensor_read_pair(*storage, (std::size_t)index, &re, &im)) {
                error.set("tensor.index", "invalid tensor element index");
                return raise_tensor_error(error);
            }
            struct list_value_t *pair = newtupleval();
            pair->payload->items.push_back(newfloatval(re));
            pair->payload->items.push_back(newfloatval(im));
            return (struct value_t *)pair;
        }
        case B_tensor_set_pair: {
            if (!check_arity(functype, args.size(), 4))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            if (!args[1] || args[1]->type != T_int ||
                ((struct int_value_t *)args[1])->value < 0) {
                error.set("tensor.index",
                          "tensor index must be a non-negative integer");
                return raise_tensor_error(error);
            }
            if (!is_numeric(args[2]) || !is_numeric(args[3])) {
                yyerror("%s expects numeric real and imaginary components",
                        tensor_builtin_name(functype));
                return NULL;
            }
            const tensor_storage_ptr &source = tensor_storage_of(value);
            if (!source)
                return raise_tensor_error(error);
            const unsigned long long index =
                (unsigned long long)((struct int_value_t *)args[1])->value;
            if (index >= source->count()) {
                error.set("tensor.index", "tensor index out of range");
                return raise_tensor_error(error);
            }
            tensor_storage_ptr storage =
                tensor_contiguous_copy(source, &error);
            if (!storage)
                return raise_tensor_error(error);
            if (!tensor_write_pair(*storage, (std::size_t)index,
                                   as_double(args[2]), as_double(args[3]),
                                   &error))
                return raise_tensor_error(error);
            return newtensorval(std::move(storage));
        }
        case B_tensor_real:
        case B_tensor_imag: {
            if (!check_arity(functype, args.size(), 1))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            const tensor_storage_ptr &storage = tensor_storage_of(value);
            if (!storage)
                return raise_tensor_error(error);
            tensor_storage_ptr result;
            bool ok = functype == B_tensor_real
                          ? tensor_real_part(storage, &result, &error)
                          : tensor_imag_part(storage, &result, &error);
            if (!ok)
                return raise_tensor_error(error);
            return newtensorval(std::move(result));
        }
        case B_tensor_conj: {
            if (!check_arity(functype, args.size(), 1))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            const tensor_storage_ptr &storage = tensor_storage_of(value);
            if (!storage)
                return raise_tensor_error(error);
            tensor_storage_ptr result;
            if (!tensor_conj(storage, &result, &error))
                return raise_tensor_error(error);
            return newtensorval(std::move(result));
        }
        case B_tensor_from_parts: {
            if (!check_arity(functype, args.size(), 2))
                return NULL;
            struct tensor_value_t *real_value =
                require_tensor(functype, args[0]);
            struct tensor_value_t *imag_value =
                require_tensor(functype, args[1]);
            if (!real_value || !imag_value)
                return NULL;
            const tensor_storage_ptr &real = tensor_storage_of(real_value);
            const tensor_storage_ptr &imag = tensor_storage_of(imag_value);
            tensor_storage_ptr result;
            if (!tensor_from_parts(real, imag, &result, &error))
                return raise_tensor_error(error);
            return newtensorval(std::move(result));
        }
        case B_tensor_set: {
            if (!check_arity(functype, args.size(), 3))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            if (!args[1] || args[1]->type != T_int ||
                ((struct int_value_t *)args[1])->value < 0) {
                error.set("tensor.index",
                          "tensor index must be a non-negative integer");
                return raise_tensor_error(error);
            }
            if (!is_numeric(args[2])) {
                yyerror("%s expects a numeric value, got %s",
                        tensor_builtin_name(functype), typename_of(args[2]));
                return NULL;
            }
            const tensor_storage_ptr &source = tensor_storage_of(value);
            if (!source)
                return raise_tensor_error(error);
            if (tensor_dtype_is_complex(source->dtype)) {
                error.set("tensor.unsupported_dtype",
                          "tensor.set cannot write a complex scalar; use set_pair");
                return raise_tensor_error(error);
            }
            const unsigned long long index =
                (unsigned long long)((struct int_value_t *)args[1])->value;
            if (index >= source->count()) {
                error.set("tensor.index", "tensor index out of range");
                return raise_tensor_error(error);
            }
            tensor_storage_ptr storage =
                tensor_contiguous_copy(source, &error);
            if (!storage)
                return raise_tensor_error(error);
            if (!write_element(*storage, (std::size_t)index, args[2], error))
                return raise_tensor_error(error);
            return newtensorval(std::move(storage));
        }
        case B_tensor_set_many: {
            if (!check_arity(functype, args.size(), 3))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            const tensor_storage_ptr &source = tensor_storage_of(value);
            if (!source)
                return raise_tensor_error(error);
            std::vector<std::size_t> indices;
            if (!collect_indices(args[1], "set_many indices", indices, error))
                return raise_tensor_error(error);
            numeric_values values;
            if (!collect_numeric_values(args[2], values, error,
                                        tensor_dtype_is_complex(source->dtype)))
                return raise_tensor_error(error);
            if (values.shape.size() != 1) {
                error.set("tensor.shape_mismatch",
                          "set_many values must be rank 1");
                return raise_tensor_error(error);
            }
            if (numeric_values_count(values) != indices.size()) {
                error.set("tensor.shape_mismatch",
                          "set_many indices and values length differ");
                return raise_tensor_error(error);
            }
            for (std::size_t index : indices) {
                if (index >= source->count()) {
                    error.set("tensor.index", "tensor index out of range");
                    return raise_tensor_error(error);
                }
            }
            tensor_storage_ptr storage =
                tensor_contiguous_copy(source, &error);
            if (!storage)
                return raise_tensor_error(error);
            for (std::size_t i = 0; i < indices.size(); ++i) {
                if (!write_numeric_value(*storage, indices[i], values, i,
                                         error))
                    return raise_tensor_error(error);
            }
            return newtensorval(std::move(storage));
        }
        case B_tensor_set_slice:
        case B_tensor_set_slice_in_place: {
            if (!check_arity(functype, args.size(), 5))
                return NULL;
            return set_slice_value(
                args, error, functype == B_tensor_set_slice_in_place);
        }
        case B_tensor_set_at: {
            if (!check_arity(functype, args.size(), 3))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            const tensor_storage_ptr &source = tensor_storage_of(value);
            if (!source)
                return raise_tensor_error(error);
            if (tensor_dtype_is_complex(source->dtype)) {
                error.set("tensor.unsupported_dtype",
                          "tensor.set_at requires a real dtype");
                return raise_tensor_error(error);
            }
            if (!is_numeric(args[2])) {
                yyerror("%s expects a numeric value, got %s",
                        tensor_builtin_name(functype), typename_of(args[2]));
                return NULL;
            }
            std::vector<std::size_t> coordinate;
            if (!coordinate_arg(args[1], source->rank(), coordinate, error))
                return raise_tensor_error(error);
            std::size_t flat = 0;
            if (!coordinate_to_flat(*source, coordinate, flat, error))
                return raise_tensor_error(error);
            tensor_storage_ptr storage =
                tensor_contiguous_copy(source, &error);
            if (!storage)
                return raise_tensor_error(error);
            if (!write_element(*storage, flat, args[2], error))
                return raise_tensor_error(error);
            return newtensorval(std::move(storage));
        }
        case B_tensor_set_many_at: {
            if (!check_arity(functype, args.size(), 3))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            const tensor_storage_ptr &source = tensor_storage_of(value);
            if (!source)
                return raise_tensor_error(error);
            if (!args[1] || args[1]->type != T_list) {
                error.set("tensor.dtype_mismatch",
                          "set_many_at coordinates must be a list of lists");
                return raise_tensor_error(error);
            }
            const auto &coordinates =
                ((struct list_value_t *)args[1])->payload->items;
            std::vector<std::size_t> indices;
            indices.reserve(coordinates.size());
            std::vector<std::size_t> coordinate;
            for (struct value_t *entry : coordinates) {
                if (!coordinate_arg(entry, source->rank(), coordinate, error))
                    return raise_tensor_error(error);
                std::size_t flat = 0;
                if (!coordinate_to_flat(*source, coordinate, flat, error))
                    return raise_tensor_error(error);
                indices.push_back(flat);
            }
            numeric_values values;
            if (!collect_numeric_values(args[2], values, error,
                                        tensor_dtype_is_complex(source->dtype)))
                return raise_tensor_error(error);
            if (values.shape.size() != 1) {
                error.set("tensor.shape_mismatch",
                          "set_many_at values must be rank 1");
                return raise_tensor_error(error);
            }
            if (numeric_values_count(values) != indices.size()) {
                error.set("tensor.shape_mismatch",
                          "set_many_at coordinates and values length differ");
                return raise_tensor_error(error);
            }
            tensor_storage_ptr storage =
                tensor_contiguous_copy(source, &error);
            if (!storage)
                return raise_tensor_error(error);
            for (std::size_t i = 0; i < indices.size(); ++i) {
                if (!write_numeric_value(*storage, indices[i], values, i,
                                         error))
                    return raise_tensor_error(error);
            }
            return newtensorval(std::move(storage));
        }
        case B_tensor_bmm: {
            if (!check_arity(functype, args.size(), 2))
                return NULL;
            struct tensor_value_t *left = require_tensor(functype, args[0]);
            struct tensor_value_t *right = require_tensor(functype, args[1]);
            if (!left || !right)
                return NULL;
            tensor_storage_ptr result;
            if (!tensor_bmm(tensor_storage_of(left), tensor_storage_of(right),
                            &result, &error))
                return raise_tensor_error(error);
            return newtensorval(std::move(result));
        }
        case B_tensor_broadcast_to: {
            if (!check_arity(functype, args.size(), 2))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            std::vector<std::size_t> shape;
            if (!shape_arg(args[1], shape, error))
                return raise_tensor_error(error);
            tensor_storage_ptr result;
            if (!tensor_broadcast_to(tensor_storage_of(value), shape, &result,
                                     &error))
                return raise_tensor_error(error);
            return newtensorval(std::move(result));
        }
        case B_tensor_concat: {
            if (!check_arity(functype, args.size(), 2))
                return NULL;
            if (!args[0] || args[0]->type != T_list) {
                yyerror("%s expects a list of tensors",
                        tensor_builtin_name(functype));
                return NULL;
            }
            std::size_t dim = 0;
            if (!nonnegative_int_arg(args[1], "concat dimension", dim, error))
                return raise_tensor_error(error);
            std::vector<tensor_storage_ptr> inputs;
            for (struct value_t *item :
                 ((struct list_value_t *)args[0])->payload->items) {
                struct tensor_value_t *tensor =
                    require_tensor(functype, item);
                if (!tensor)
                    return NULL;
                inputs.push_back(tensor_storage_of(tensor));
            }
            tensor_storage_ptr result;
            if (!tensor_concat(inputs, dim, &result, &error))
                return raise_tensor_error(error);
            return newtensorval(std::move(result));
        }
        case B_tensor_split: {
            if (!check_arity(functype, args.size(), 3))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            std::size_t dim = 0;
            std::size_t parts = 0;
            if (!nonnegative_int_arg(args[1], "split dimension", dim, error) ||
                !nonnegative_int_arg(args[2], "split parts", parts, error))
                return raise_tensor_error(error);
            std::vector<tensor_storage_ptr> pieces;
            if (!tensor_split(tensor_storage_of(value), dim, parts, &pieces,
                              &error))
                return raise_tensor_error(error);
            struct list_value_t *out = newlistval();
            for (auto &piece : pieces)
                out->payload->items.push_back(newtensorval(std::move(piece)));
            return (struct value_t *)out;
        }
        case B_tensor_gather: {
            if (!check_arity(functype, args.size(), 3))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            struct tensor_value_t *indices = require_tensor(functype, args[1]);
            if (!value || !indices)
                return NULL;
            std::size_t dim = 0;
            if (!nonnegative_int_arg(args[2], "gather dimension", dim, error))
                return raise_tensor_error(error);
            tensor_storage_ptr result;
            if (!tensor_index_select(tensor_storage_of(value),
                                     tensor_storage_of(indices), dim, &result,
                                     &error))
                return raise_tensor_error(error);
            return newtensorval(std::move(result));
        }
        case B_tensor_quantize_symmetric: {
            if (!check_arity_range(functype, args.size(), 1, 2))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            std::size_t bits = 8;
            if (args.size() == 2 &&
                !nonnegative_int_arg(args[1], "quantize bits", bits, error))
                return raise_tensor_error(error);
            tensor_storage_ptr values;
            tensor_storage_ptr scale;
            if (!tensor_quantize_symmetric(
                    tensor_storage_of(value), (int)bits, &values, &scale,
                    &error))
                return raise_tensor_error(error);
            struct list_value_t *out = newlistval();
            out->payload->items.push_back(newtensorval(std::move(values)));
            out->payload->items.push_back(newtensorval(std::move(scale)));
            return (struct value_t *)out;
        }
        case B_tensor_quantize_symmetric_axis: {
            if (!check_arity_range(functype, args.size(), 2, 3))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            std::size_t dim = 0;
            if (!nonnegative_int_arg(args[1], "quantize axis", dim, error))
                return raise_tensor_error(error);
            std::size_t bits = 8;
            if (args.size() == 3 &&
                !nonnegative_int_arg(args[2], "quantize bits", bits, error))
                return raise_tensor_error(error);
            tensor_storage_ptr values;
            tensor_storage_ptr scale;
            if (!tensor_quantize_symmetric_axis(
                    tensor_storage_of(value), dim, (int)bits, &values, &scale,
                    &error))
                return raise_tensor_error(error);
            struct list_value_t *out = newlistval();
            out->payload->items.push_back(newtensorval(std::move(values)));
            out->payload->items.push_back(newtensorval(std::move(scale)));
            return (struct value_t *)out;
        }
        case B_tensor_dequantize_symmetric: {
            if (!check_arity_range(functype, args.size(), 3, 4))
                return NULL;
            struct tensor_value_t *values = require_tensor(functype, args[0]);
            struct tensor_value_t *scale = require_tensor(functype, args[1]);
            if (!values || !scale)
                return NULL;
            std::size_t dim = 0;
            if (!nonnegative_int_arg(args[2], "dequantize axis", dim, error))
                return raise_tensor_error(error);
            tensor_dtype dtype = TENSOR_F64;
            if (args.size() == 4 && !dtype_arg(args[3], dtype, error))
                return raise_tensor_error(error);
            tensor_storage_ptr result;
            if (!tensor_dequantize_symmetric(
                    tensor_storage_of(values), tensor_storage_of(scale),
                    (int)dim, dtype, &result, &error))
                return raise_tensor_error(error);
            return newtensorval(std::move(result));
        }
        case B_tensor_unfold2d: {
            if (!check_arity_range(functype, args.size(), 3, 7))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            std::size_t kernel_h = 0;
            std::size_t kernel_w = 0;
            std::size_t stride_h = 1;
            std::size_t stride_w = 1;
            std::size_t padding = 0;
            std::size_t dilation = 1;
            if (!nonnegative_int_arg(args[1], "unfold2d kernel_h", kernel_h,
                                     error) ||
                !nonnegative_int_arg(args[2], "unfold2d kernel_w", kernel_w,
                                     error))
                return raise_tensor_error(error);
            if (args.size() >= 4 &&
                !nonnegative_int_arg(args[3], "unfold2d stride_h", stride_h,
                                     error))
                return raise_tensor_error(error);
            if (args.size() >= 5 &&
                !nonnegative_int_arg(args[4], "unfold2d stride_w", stride_w,
                                     error))
                return raise_tensor_error(error);
            if (args.size() >= 6 &&
                !nonnegative_int_arg(args[5], "unfold2d padding", padding,
                                     error))
                return raise_tensor_error(error);
            if (args.size() >= 7 &&
                !nonnegative_int_arg(args[6], "unfold2d dilation", dilation,
                                     error))
                return raise_tensor_error(error);
            tensor_storage_ptr result;
            if (!tensor_unfold2d(tensor_storage_of(value), kernel_h,
                                 kernel_w, stride_h, stride_w, padding,
                                 dilation, &result, &error))
                return raise_tensor_error(error);
            return newtensorval(std::move(result));
        }
        case B_tensor_matmul_i8_scaled: {
            if (!check_arity_range(functype, args.size(), 4, 6))
                return NULL;
            struct tensor_value_t *left = require_tensor(functype, args[0]);
            struct tensor_value_t *right = require_tensor(functype, args[1]);
            struct tensor_value_t *scale = require_tensor(functype, args[2]);
            if (!left || !right || !scale)
                return NULL;
            std::size_t dim = 0;
            if (!nonnegative_int_arg(args[3], "matmul_i8_scaled axis", dim,
                                     error))
                return raise_tensor_error(error);
            tensor_storage_ptr bias;
            if (args.size() >= 5 && args[4] && args[4]->type != T_null) {
                struct tensor_value_t *bias_value =
                    require_tensor(functype, args[4]);
                if (!bias_value)
                    return NULL;
                bias = tensor_storage_of(bias_value);
            }
            tensor_dtype dtype = TENSOR_F64;
            if (args.size() == 6 && !dtype_arg(args[5], dtype, error))
                return raise_tensor_error(error);
            tensor_storage_ptr result;
            if (!tensor_matmul_i8_scaled(
                    tensor_storage_of(left), tensor_storage_of(right),
                    tensor_storage_of(scale), (int)dim, bias, dtype, &result,
                    &error))
                return raise_tensor_error(error);
            return newtensorval(std::move(result));
        }
        case B_tensor_conv2d_i8_scaled: {
            if (!check_arity_range(functype, args.size(), 3, 9))
                return NULL;
            struct tensor_value_t *x = require_tensor(functype, args[0]);
            struct tensor_value_t *weight = require_tensor(functype, args[1]);
            struct tensor_value_t *scale = require_tensor(functype, args[2]);
            if (!x || !weight || !scale)
                return NULL;
            std::size_t stride = 1;
            std::size_t padding = 0;
            std::size_t dilation = 1;
            std::size_t groups = 1;
            if (args.size() >= 4 &&
                !nonnegative_int_arg(args[3], "conv2d_i8_scaled stride",
                                     stride, error))
                return raise_tensor_error(error);
            if (args.size() >= 5 &&
                !nonnegative_int_arg(args[4], "conv2d_i8_scaled padding",
                                     padding, error))
                return raise_tensor_error(error);
            if (args.size() >= 6 &&
                !nonnegative_int_arg(args[5], "conv2d_i8_scaled dilation",
                                     dilation, error))
                return raise_tensor_error(error);
            if (args.size() >= 7 &&
                !nonnegative_int_arg(args[6], "conv2d_i8_scaled groups",
                                     groups, error))
                return raise_tensor_error(error);
            tensor_storage_ptr bias;
            if (args.size() >= 8 && args[7] && args[7]->type != T_null) {
                struct tensor_value_t *bias_value =
                    require_tensor(functype, args[7]);
                if (!bias_value)
                    return NULL;
                bias = tensor_storage_of(bias_value);
            }
            tensor_dtype dtype = TENSOR_F64;
            if (args.size() == 9 && !dtype_arg(args[8], dtype, error))
                return raise_tensor_error(error);
            tensor_storage_ptr result;
            if (!tensor_conv2d_i8_scaled(
                    tensor_storage_of(x), tensor_storage_of(weight),
                    tensor_storage_of(scale), stride, padding, dilation,
                    groups, bias, dtype, &result, &error))
                return raise_tensor_error(error);
            return newtensorval(std::move(result));
        }
        case B_tensor_to_list: {
            if (!check_arity(functype, args.size(), 1))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            const tensor_storage_ptr &storage = tensor_storage_of(value);
            if (!storage)
                return raise_tensor_error(error);
            struct list_value_t *out = newlistval();
            if (tensor_dtype_is_complex(storage->dtype)) {
                for (std::size_t i = 0; i < storage->count(); ++i) {
                    double re = 0.0;
                    double im = 0.0;
                    if (!tensor_read_pair(*storage, i, &re, &im)) {
                        error.set("tensor.index",
                                  "invalid tensor element index");
                        freeval((struct value_t *)out);
                        return raise_tensor_error(error);
                    }
                    struct list_value_t *pair = newtupleval();
                    pair->payload->items.push_back(newfloatval(re));
                    pair->payload->items.push_back(newfloatval(im));
                    out->payload->items.push_back((struct value_t *)pair);
                }
            } else {
                for (std::size_t i = 0; i < storage->count(); ++i)
                    out->payload->items.push_back(number_at(*storage, i));
            }
            return (struct value_t *)out;
        }
        case B_tensor_slice: {
            if (!check_arity_range(functype, args.size(), 4, 5))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            std::size_t dim = 0;
            std::size_t start = 0;
            std::size_t stop = 0;
            if (!nonnegative_int_arg(args[1], "slice dimension", dim, error) ||
                !nonnegative_int_arg(args[2], "slice start", start, error) ||
                !nonnegative_int_arg(args[3], "slice stop", stop, error))
                return raise_tensor_error(error);
            long long step = 1;
            if (args.size() == 5) {
                if (!args[4] || args[4]->type != T_int) {
                    error.set("tensor.dtype_mismatch",
                              "slice step must be an integer");
                    return raise_tensor_error(error);
                }
                step = ((struct int_value_t *)args[4])->value;
                if (step == 0) {
                    error.set("tensor.invalid_value",
                              "slice step cannot be zero");
                    return raise_tensor_error(error);
                }
            }
            const tensor_storage_ptr &storage = tensor_storage_of(value);
            if (!storage)
                return raise_tensor_error(error);
            if (step > 0) {
                return tensor_from_storage(
                    tensor_slice_step_view(storage, dim, start, stop,
                                           (std::size_t)step, &error),
                    error);
            }
            return tensor_from_storage(
                tensor_slice_reverse_copy(storage, dim, start, stop,
                                          (std::size_t)(-step), &error),
                error);
        }
        case B_tensor_transpose: {
            if (!check_arity(functype, args.size(), 1))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            const tensor_storage_ptr &storage = tensor_storage_of(value);
            if (!storage)
                return raise_tensor_error(error);
            return tensor_from_storage(tensor_transpose_view(storage, &error),
                                       error);
        }
        case B_tensor_reshape: {
            if (!check_arity(functype, args.size(), 2))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            std::vector<std::size_t> shape;
            if (!shape_arg(args[1], shape, error))
                return raise_tensor_error(error);
            const tensor_storage_ptr &storage = tensor_storage_of(value);
            if (!storage)
                return raise_tensor_error(error);
            return tensor_from_storage(
                tensor_reshape_view(storage, shape, &error), error);
        }
        case B_tensor_contiguous: {
            if (!check_arity(functype, args.size(), 1))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            const tensor_storage_ptr &storage = tensor_storage_of(value);
            if (!storage)
                return raise_tensor_error(error);
            if (storage->is_contiguous())
                return newtensorval(storage);
            return tensor_from_storage(
                tensor_contiguous_copy(storage, &error), error);
        }
        case B_tensor_astype: {
            if (!check_arity(functype, args.size(), 2))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            tensor_dtype dtype = TENSOR_F64;
            if (!dtype_arg(args[1], dtype, error))
                return raise_tensor_error(error);
            const tensor_storage_ptr &storage = tensor_storage_of(value);
            if (!storage)
                return raise_tensor_error(error);
            return tensor_from_storage(
                tensor_astype_copy(storage, dtype, &error), error);
        }
        default:
            yyerror("unknown built-in function %d", functype);
            return NULL;
    }
}
