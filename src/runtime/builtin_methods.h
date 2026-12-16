#ifndef SKI_BUILTIN_METHODS_H
#define SKI_BUILTIN_METHODS_H

#include <cstddef>
#include <cstdint>

/*
 * Method metadata shared by the value runtime (ref receiver dispatch) and the
 * interpreter's builtin registry (type checking).  Keep this layer free of
 * interpreter dependencies: it only names methods and their effects.
 */
enum class builtin_receiver : uint8_t {
    none = 0,
    list,
    dict,
    set,
    deque,
    heap,
    string,
    bytes,
    tuple,
    pair,
    generator,
    tensor,
};

/* What a ref receiver does with the method result. */
enum class builtin_effect : uint8_t {
    none = 0,
    read_only,
    replace_target,
};

struct builtin_method_info {
    const char *module; /* private module key, for example "_list" */
    const char *name;
    builtin_receiver receiver;
    bool callable;         /* exposed as a method by the type checker */
    builtin_effect effect; /* ref receiver write-back behavior */
    /* Optional public std path when it differs from <module>.<name>. */
    const char *canonical = nullptr;
};

const builtin_method_info *builtin_method_infos(std::size_t &count);
const builtin_method_info *find_builtin_method_info(
    builtin_receiver receiver, const char *name);

#endif
