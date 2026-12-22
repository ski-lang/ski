#ifndef SKI_AOT_PROVIDER_H
#define SKI_AOT_PROVIDER_H

#include <cstdint>

/*
 * Versioned helper table passed from the runtime to a native code provider.
 * Values stay opaque pointers here so generated code never depends on the
 * runtime's value layout or C++ ABI.
 *
 * Ownership contract:
 *   make_int/dup_value/null_value -> owned result
 *   int_value/binary_op/unary_op/compare_values -> borrow their arguments
 *   binary_op/unary_op take the source operator character ('+', '-', ...)
 *   compare_values returns 1 (true), 0 (false) or -1 (invalid operands)
 *   release_value -> consumes one owned value
 */
struct ski_aot_helpers {
    std::uint64_t version;
    void *(*make_int)(long long);
    long long (*int_value)(void *);
    void *(*binary_op)(long long, void *, void *);
    void (*release_value)(void *);
    void *(*dup_value)(void *);
    void *(*unary_op)(long long, void *);
    long long (*compare_values)(long long, void *, void *);
    void *(*null_value)();
};

inline constexpr std::uint64_t kSkiAotHelpersVersion = 3;

#endif
