#ifndef SKI_TENSOR_OP_H_
#define SKI_TENSOR_OP_H_

#include "tensor.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

/* Tensor extension op registry.
 *
 * The built-in tensor kernels keep using the direct functions in tensor.h.
 * This registry is for optional operations and backends.  Plugins register a
 * descriptor once; callers can either resolve it by name per call or bind it
 * into a stable handle that caches the function pointer. */

enum tensor_op_flags : std::uint32_t {
    TENSOR_OP_FLAG_DETERMINISTIC = 1U << 0,
    TENSOR_OP_FLAG_THREAD_SAFE = 1U << 1,
    TENSOR_OP_FLAG_IN_PLACE = 1U << 2
};

struct tensor_op_options {
    bool deterministic = true;
    bool allow_inplace = false;
};

/* Optional owner used by native plugins to track live bound handles.  The
 * tensor_op layer only calls bind/unbind; plugin lifetime policy lives in the
 * owner implementation. */
struct tensor_op_owner {
    virtual ~tensor_op_owner() = default;
    virtual void bind() = 0;
    virtual void unbind() = 0;
};

using tensor_op_fn = bool (*)(const std::vector<tensor_storage_ptr> &inputs,
                              const tensor_op_options &options,
                              std::vector<tensor_storage_ptr> *outputs,
                              void *user_data,
                              tensor_error *error);

struct tensor_op_desc {
    std::string name;
    std::uint32_t version = 1;
    std::uint32_t flags = TENSOR_OP_FLAG_DETERMINISTIC;
    std::size_t input_count = 0;
    std::size_t output_count = 0;
    tensor_op_fn call = nullptr;
    void *user_data = nullptr;
    std::shared_ptr<tensor_op_owner> owner;
};

/* A bound descriptor owns a copy of the registration data.  Removing the op
 * from the registry does not invalidate existing bound handles; plugin unload
 * must wait until every bound handle has been released. */
struct tensor_bound_op {
    tensor_op_desc desc;

    explicit tensor_bound_op(tensor_op_desc descriptor)
        : desc(std::move(descriptor)) {
        if (desc.owner)
            desc.owner->bind();
    }
    ~tensor_bound_op() {
        if (desc.owner)
            desc.owner->unbind();
    }

    tensor_bound_op(const tensor_bound_op &) = delete;
    tensor_bound_op &operator=(const tensor_bound_op &) = delete;
};

using tensor_bound_op_ptr = std::shared_ptr<const tensor_bound_op>;

bool tensor_op_register(const tensor_op_desc &op, tensor_error *error);
bool tensor_op_unregister(const std::string &name, tensor_error *error);
bool tensor_op_has(const std::string &name);
std::vector<std::string> tensor_op_names();

/* Resolve an op once.  The returned handle keeps the descriptor alive even if
 * the registry entry is later removed. */
tensor_bound_op_ptr tensor_op_bind(const std::string &name, tensor_error *error);

/* Call a bound op directly.  This is the hot path used by typed facades. */
bool tensor_op_call_bound(const tensor_bound_op_ptr &op,
                          const std::vector<tensor_storage_ptr> &inputs,
                          const tensor_op_options &options,
                          std::vector<tensor_storage_ptr> *outputs,
                          tensor_error *error);

/* Resolve and call in one step.  Intended for dynamic op names. */
bool tensor_op_call(const std::string &name,
                    const std::vector<tensor_storage_ptr> &inputs,
                    const tensor_op_options &options,
                    std::vector<tensor_storage_ptr> *outputs,
                    tensor_error *error);

/* Optional backend override for a core operation such as "matmul".  The
 * bound handle keeps the plugin owner alive, so unloading that plugin fails
 * until the override is cleared. */
bool tensor_op_backend_set(const std::string &op_name,
                           const std::string &dtype,
                           const std::string &device,
                           tensor_bound_op_ptr backend, tensor_error *error);
bool tensor_op_backend_clear(const std::string &op_name,
                             const std::string &dtype,
                             const std::string &device = "cpu");
tensor_bound_op_ptr tensor_op_backend_get(const std::string &op_name,
                                          const std::string &dtype,
                                          const std::string &device = "cpu");

struct tensor_backend_override_info {
    std::string op;
    std::string device;
    std::string dtype;
    std::string backend;
};
std::vector<tensor_backend_override_info> tensor_op_backend_entries();

#endif
