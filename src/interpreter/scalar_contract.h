#ifndef SKI_SCALAR_CONTRACT_H
#define SKI_SCALAR_CONTRACT_H

#include <cstdint>
#include <vector>

struct value_t;

namespace ski {
namespace scalar {

/*
 * Shared exact-scalar computation contract for VM / JIT / Native AOT.
 *
 * The `try_*` functions are pure, unboxed, and return false when the
 * operation would raise a runtime error (overflow, division/modulo by zero,
 * invalid shift count, unsupported operator/code) or does not apply to the
 * given scalar kinds.  They never report diagnostics and never allocate.
 *
 * The `apply_*` functions are the corresponding owning slow paths: they
 * return a new boxed value on success, or nullptr after reporting the same
 * diagnostics as the reference `apply_binary_value` / `apply_unary_negate`
 * paths.
 */

bool int_binary(char op, long long lhs, long long rhs, long long &out);
bool byte_binary(char op, long long lhs, long long rhs, long long &out);
bool byte_mixed_shift(char op, long long lhs, long long rhs, bool lhs_byte,
                      long long &out);
bool float_binary(char op, double lhs, double rhs, double &out);
bool int_negate(long long value, long long &out);
bool float_negate(double value, double &out);
bool increment_int(long long value, int delta, long long &out);
bool increment_float(double value, int delta, double &out);

/* Compare codes match do_compare(): 1 >, 2 <, 3 !=, 4 ==, 5 >=, 6 <=. */
bool compare_int(int code, long long lhs, long long rhs, bool &out);
bool compare_float(int code, double lhs, double rhs, bool &out);
bool compare_bool(int code, bool lhs, bool rhs, bool &out);
bool truthy_int(long long value);
bool truthy_float(double value);

value_t *apply_int_binary(char op, long long lhs, long long rhs);
value_t *apply_byte_binary(char op, long long lhs, long long rhs);
value_t *apply_byte_mixed_shift(char op, long long lhs, long long rhs,
                                bool lhs_byte);
value_t *apply_float_binary(char op, double lhs, double rhs);
value_t *apply_int_negate(long long value);
value_t *apply_float_negate(double value);

/* Constant-key global container read for scalar fast paths.  The helper
 * returns owned scalar bits (float as IEEE-754 bits) and reports the same
 * key/symbol errors as the generic member-read path on failure. */
enum class ScalarIndexKeyKind : std::uint8_t {
    Int = 1,
    Float = 2,
    Bool = 3,
    Char = 4,
    Byte = 5,
    String = 6,
};

bool read_global_const_index(long long base_slot, const char *base_name,
                             std::uint8_t key_kind, std::uint64_t key_bits,
                             const char *key_string, std::size_t key_len,
                             std::uint8_t out_kind, std::uint64_t &out_bits);
bool read_global_const_index_value(long long base_slot,
                                   const char *base_name,
                                   const value_t *key,
                                   std::uint8_t out_kind,
                                   std::uint64_t &out_bits);

/* Read one closed scalar field from a value receiver for the shared method
 * scalar fast path.  Checks the struct payload and optional field name/index;
 * returns false without diagnostics when the receiver does not match. */
bool read_struct_field_bits(const value_t *receiver, std::uint32_t field_index,
                            const char *field_name, std::uint8_t kind,
                            std::uint64_t &out_bits);

/* Pack a scalar direct-call signature (return kind + parameter kinds) for the
 * AOT helper table.  Kinds use the bytecode ScalarKind numeric values. */
std::uint64_t pack_scalar_direct_signature(
    std::uint8_t return_kind,
    const std::vector<std::uint8_t> &param_kinds);
bool unpack_scalar_direct_signature(
    std::uint64_t packed, std::uint8_t &return_kind,
    std::vector<std::uint8_t> &param_kinds);

/* Opt-in scalar guard profiling (SKI_SCALAR_STATS=1).  Counters classify
 * guard misses by whether the rejected target is cross-module (different
 * package/source); disabled runs only test the cached bool. */
enum class ScalarGuardChannel : std::uint8_t {
    AotGuard,
    AotResolve,
    JitGuard,
    JitResolve,
    VmFrame,
    Count,
};

extern bool scalar_stats_enabled;
void scalar_stats_note_guard_impl(ScalarGuardChannel channel, bool ok,
                                  bool cross_module);
inline void scalar_stats_note_guard(ScalarGuardChannel channel, bool ok,
                                    bool cross_module) {
    if (scalar_stats_enabled)
        scalar_stats_note_guard_impl(channel, ok, cross_module);
}
void scalar_stats_report();

} // namespace scalar
} // namespace ski

#endif
