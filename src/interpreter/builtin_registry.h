#ifndef SKI_BUILTIN_REGISTRY_H
#define SKI_BUILTIN_REGISTRY_H

#include <cstddef>
#include <cstdint>
#include <string>

#include "builtin_methods.h"
#include "std_layers.h"

namespace ski {
namespace builtins {

enum class builtin_kind : uint8_t {
    Any,
    Number,
    Int,
    Bool,
    String,
    Bytes,
    Char,
    Byte,
};

struct builtin_signature {
    uint8_t arity = 0;
    builtin_kind args[3] = {builtin_kind::Any, builtin_kind::Any,
                            builtin_kind::Any};
    builtin_kind result = builtin_kind::Any;
};

struct builtin_spec {
    int id;
    const char *module;
    const char *name;
    /* Null keeps the hand-written typecheck path for this builtin. */
    const builtin_signature *signature;
    stdlib::std_feature feature = stdlib::std_feature::always;
    /* True when a call may suspend the current fiber (see
     * builtin_suspend.h). */
    bool suspends = false;
};

struct builtin_module_spec {
    const char *name;        /* private key, for example "_math" */
    const char *public_name; /* public module, for example "std.math" */
};

/*
 * A registry entry joined with method metadata.  `canonical` is the public
 * std path used by the type checker; `effect` drives ref receiver dispatch.
 * Entries with effect none are not callable through a ref.
 */
struct builtin_method_spec {
    builtin_receiver receiver;
    const char *name;
    std::string canonical;
    int id;
    bool callable;
    builtin_effect effect;
};

const builtin_spec *builtin_specs(std::size_t &count);
const builtin_method_spec *builtin_method_specs(std::size_t &count);
const builtin_spec *find_builtin_spec(int id);
const builtin_method_spec *find_builtin_method(builtin_receiver receiver,
                                              const char *name);
const builtin_module_spec *find_builtin_module(const char *name);
/* Look up a migrated builtin by its user-visible std path, for example
 * "std.math.sqrt". Returns null for custom/special paths. */
const builtin_spec *find_builtin_spec_path(const char *path);
/* Verify that descriptors sharing an ID never declare conflicting simple
 * signatures. Returns false and fills `error` on a conflict. */
bool validate_builtin_specs(std::string &error);

} // namespace builtins
} // namespace ski

#endif
