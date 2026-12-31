#include "scalar_contract.h"

#include "scopestack.h"
#include "symbol.h"
#include "structtype.h"
#include "value_ops.h"
#include "valuetype.h"
#include "vm_eval.h"

#include <atomic>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace ski {
namespace scalar {

namespace {

enum StatIndex : std::size_t {
    kStatGuardChecks = 0,
    kStatGuardHits,
    kStatGuardMissCrossModule,
    kStatGuardMissOther,
    kStatCount
};

std::atomic<unsigned long long> g_guard_stats[
    static_cast<std::size_t>(ScalarGuardChannel::Count)][kStatCount];

bool scalar_stats_env_enabled() {
    const char *raw = std::getenv("SKI_SCALAR_STATS");
    if (!raw || !*raw)
        return false;
    return std::strcmp(raw, "0") != 0 &&
           std::strcmp(raw, "false") != 0 &&
           std::strcmp(raw, "off") != 0 &&
           std::strcmp(raw, "no") != 0;
}

const char *guard_channel_name(ScalarGuardChannel channel) {
    switch (channel) {
        case ScalarGuardChannel::AotGuard: return "aot guard";
        case ScalarGuardChannel::AotResolve: return "aot resolve";
        case ScalarGuardChannel::JitGuard: return "jit guard";
        case ScalarGuardChannel::JitResolve: return "jit resolve";
        case ScalarGuardChannel::VmFrame: return "vm frame";
        default: return "unknown";
    }
}

} // namespace

bool scalar_stats_enabled = scalar_stats_env_enabled();

void scalar_stats_note_guard_impl(ScalarGuardChannel channel, bool ok,
                                  bool cross_module) {
    const std::size_t index = static_cast<std::size_t>(channel);
    if (index >= static_cast<std::size_t>(ScalarGuardChannel::Count))
        return;
    auto &stats = g_guard_stats[index];
    stats[kStatGuardChecks].fetch_add(1, std::memory_order_relaxed);
    if (ok)
        stats[kStatGuardHits].fetch_add(1, std::memory_order_relaxed);
    else if (cross_module)
        stats[kStatGuardMissCrossModule].fetch_add(
            1, std::memory_order_relaxed);
    else
        stats[kStatGuardMissOther].fetch_add(1, std::memory_order_relaxed);
}

void scalar_stats_report() {
    if (!scalar_stats_enabled)
        return;
    for (std::size_t i = 0;
         i < static_cast<std::size_t>(ScalarGuardChannel::Count); ++i) {
        const auto &stats = g_guard_stats[i];
        const unsigned long long checks =
            stats[kStatGuardChecks].load(std::memory_order_relaxed);
        const unsigned long long hits =
            stats[kStatGuardHits].load(std::memory_order_relaxed);
        const unsigned long long miss_cross =
            stats[kStatGuardMissCrossModule].load(
                std::memory_order_relaxed);
        const unsigned long long miss_other =
            stats[kStatGuardMissOther].load(std::memory_order_relaxed);
        std::fprintf(
            stderr,
            "[scalar-stats] %s checks=%llu hits=%llu "
            "miss_cross_module=%llu miss_other=%llu\n",
            guard_channel_name(static_cast<ScalarGuardChannel>(i)), checks,
            hits, miss_cross, miss_other);
    }
}

bool int_binary(char op, long long lhs, long long rhs, long long &out) {
    const __int128 x = lhs;
    const __int128 y = rhs;
    switch (op) {
        case '+':
        case '-':
        case '*': {
            __int128 result = 0;
            if (op == '+')
                result = x + y;
            else if (op == '-')
                result = x - y;
            else
                result = x * y;
            if (result < LLONG_MIN || result > LLONG_MAX)
                return false;
            out = (long long)result;
            return true;
        }
        case '/':
            if (rhs == 0 || (lhs == LLONG_MIN && rhs == -1))
                return false;
            out = lhs / rhs;
            return true;
        case '%':
            if (rhs == 0)
                return false;
            out = rhs == -1 ? 0 : lhs % rhs;
            return true;
        case '&':
            out = lhs & rhs;
            return true;
        case '|':
            out = lhs | rhs;
            return true;
        case '^':
            out = lhs ^ rhs;
            return true;
        case 's':
            if (rhs < 0 || rhs >= 64)
                return false;
            out = (long long)((unsigned long long)lhs << rhs);
            return true;
        case 'r':
            if (rhs < 0 || rhs >= 64)
                return false;
            out = lhs >> rhs;
            return true;
        case 'z':
            if (rhs < 0 || rhs >= 64)
                return false;
            out = (long long)((unsigned long long)lhs >> rhs);
            return true;
        default:
            return false;
    }
}

bool byte_binary(char op, long long lhs, long long rhs, long long &out) {
    const unsigned int x = (unsigned int)lhs & 0xFFu;
    const unsigned int y = (unsigned int)rhs & 0xFFu;
    switch (op) {
        case '+':
        case '-':
        case '*': {
            __int128 result = 0;
            if (op == '+')
                result = (__int128)x + y;
            else if (op == '-')
                result = (__int128)x - y;
            else
                result = (__int128)x * y;
            out = (long long)((unsigned __int128)result & 0xFFu);
            return true;
        }
        case '/':
            if (y == 0)
                return false;
            out = (long long)((x / y) & 0xFFu);
            return true;
        case '%':
            if (y == 0)
                return false;
            out = (long long)((x % y) & 0xFFu);
            return true;
        case '&':
            out = (long long)(x & y);
            return true;
        case '|':
            out = (long long)(x | y);
            return true;
        case '^':
            out = (long long)(x ^ y);
            return true;
        case 's':
            if (rhs < 0 || rhs >= 8)
                return false;
            out = (long long)((x << (unsigned int)rhs) & 0xFFu);
            return true;
        case 'r':
        case 'z':
            if (rhs < 0 || rhs >= 8)
                return false;
            out = (long long)(x >> (unsigned int)rhs);
            return true;
        default:
            return false;
    }
}

bool byte_mixed_shift(char op, long long lhs, long long rhs, bool lhs_byte,
                      long long &out) {
    if (lhs_byte) {
        if (rhs < 0 || rhs >= 8)
            return false;
        const unsigned int bits = (unsigned int)lhs & 0xFFu;
        if (op == 's')
            out = (long long)(bits << (unsigned int)rhs);
        else if (op == 'r' || op == 'z')
            out = (long long)(bits >> (unsigned int)rhs);
        else
            return false;
        return true;
    }
    if (rhs < 0 || rhs >= 64)
        return false;
    if (op == 's')
        out = (long long)((unsigned long long)lhs << (unsigned int)rhs);
    else if (op == 'z')
        out = (long long)((unsigned long long)lhs >> (unsigned int)rhs);
    else if (op == 'r')
        out = lhs >> (unsigned int)rhs;
    else
        return false;
    return true;
}

bool float_binary(char op, double lhs, double rhs, double &out) {
    switch (op) {
        case '+':
            out = lhs + rhs;
            return true;
        case '-':
            out = lhs - rhs;
            return true;
        case '*':
            out = lhs * rhs;
            return true;
        case '/':
            if (rhs == 0.0)
                return false;
            out = lhs / rhs;
            return true;
        case '%':
            if (rhs == 0.0)
                return false;
            out = std::fmod(lhs, rhs);
            return true;
        default:
            return false;
    }
}

bool int_negate(long long value, long long &out) {
    if (value == LLONG_MIN)
        return false;
    out = -value;
    return true;
}

bool float_negate(double value, double &out) {
    out = -value;
    return true;
}

bool increment_int(long long value, int delta, long long &out) {
    return int_binary(delta >= 0 ? '+' : '-', value,
                      delta >= 0 ? (long long)delta : -(long long)delta, out);
}

bool increment_float(double value, int delta, double &out) {
    out = value + (double)delta;
    return true;
}

bool compare_int(int code, long long lhs, long long rhs, bool &out) {
    return ski::value_compare::int_relation(code, lhs, rhs, out);
}

bool compare_float(int code, double lhs, double rhs, bool &out) {
    return ski::value_compare::float_relation(code, lhs, rhs, out);
}

bool compare_bool(int code, bool lhs, bool rhs, bool &out) {
    return ski::value_compare::bool_relation(code, lhs, rhs, out);
}

bool truthy_int(long long value) { return value != 0; }

bool truthy_float(double value) { return value != 0.0; }

value_t *apply_int_binary(char op, long long lhs, long long rhs) {
    long long result = 0;
    if (int_binary(op, lhs, rhs, result))
        return newintval(result);
    if ((op == '/' || op == '%') && rhs == 0)
        yyerror(op == '/' ? "division by zero" : "modulo by zero");
    else if ((op == 's' || op == 'r' || op == 'z') &&
             (rhs < 0 || rhs >= 64))
        yyerror("shift count %lld out of range", rhs);
    else if (op == '+' || op == '-' || op == '*' || op == '/' ||
             op == '%')
        yyerror("integer overflow");
    else
        yyerror("unsupported compound assignment operator");
    return nullptr;
}

value_t *apply_byte_binary(char op, long long lhs, long long rhs) {
    long long result = 0;
    if (byte_binary(op, lhs, rhs, result))
        return newbyteval((unsigned int)result & 0xFFu);
    if ((op == '/' || op == '%') && ((unsigned int)rhs & 0xFFu) == 0)
        yyerror(op == '/' ? "division by zero" : "modulo by zero");
    else if ((op == 's' || op == 'r' || op == 'z') &&
             (rhs < 0 || rhs >= 8))
        yyerror("shift count %lld out of range", rhs);
    else
        yyerror("unsupported compound assignment operator");
    return nullptr;
}

value_t *apply_byte_mixed_shift(char op, long long lhs, long long rhs,
                                bool lhs_byte) {
    long long result = 0;
    if (byte_mixed_shift(op, lhs, rhs, lhs_byte, result))
        return newintval(result);
    if (op == 's' || op == 'r' || op == 'z')
        yyerror("shift count %lld out of range", rhs);
    else
        yyerror("unsupported compound assignment operator");
    return nullptr;
}

value_t *apply_float_binary(char op, double lhs, double rhs) {
    double result = 0.0;
    if (float_binary(op, lhs, rhs, result))
        return newfloatval(result);
    if ((op == '/' || op == '%') && rhs == 0.0)
        yyerror(op == '/' ? "division by zero" : "modulo by zero");
    else
        yyerror("unsupported compound assignment operator");
    return nullptr;
}

value_t *apply_int_negate(long long value) {
    long long result = 0;
    if (int_negate(value, result))
        return newintval(result);
    yyerror("integer overflow");
    return nullptr;
}

value_t *apply_float_negate(double value) {
    double result = 0.0;
    float_negate(value, result);
    return newfloatval(result);
}

bool read_global_const_index(long long base_slot, const char *base_name,
                             std::uint8_t key_kind, std::uint64_t key_bits,
                             const char *key_string, std::size_t key_len,
                             std::uint8_t out_kind, std::uint64_t &out_bits) {
    if (!base_name || !*base_name || out_kind < 1 || out_kind > 5) {
        yyerror("invalid scalar index descriptor");
        return false;
    }
    struct symbol *base = nullptr;
    scope_context &scope = active_scope_context();
    if (base_slot >= 0 &&
        static_cast<std::size_t>(base_slot) < scope.global_slots.size()) {
        struct symbol *candidate =
            scope.global_slots[static_cast<std::size_t>(base_slot)];
        if (candidate && candidate->name &&
            std::strcmp(candidate->name, base_name) == 0)
            base = candidate;
    }
    if (!base && scope.global_scope)
        base = scope.global_scope->syms.find(std::string_view(base_name));
    if (!base)
        base = lookupsym(base_name);
    if (!base) {
        yyerror("symbol not found %s", base_name);
        return false;
    }
    if (base->is_uninitialized) {
        yyerror("parameter %s is used before it is initialized", base_name);
        return false;
    }
    if (!base->val) {
        yyerror("symbol not found %s", base_name);
        return false;
    }
    int_value_t key_int{};
    float_value_t key_float{};
    bool_value_t key_bool{};
    char_value_t key_char{};
    byte_value_t key_byte{};
    string_value_t key_text{};
    value_t *key = nullptr;
    switch (static_cast<ScalarIndexKeyKind>(key_kind)) {
        case ScalarIndexKeyKind::Int:
            key_int.type = T_int;
            key_int.value = static_cast<long long>(key_bits);
            key = reinterpret_cast<value_t *>(&key_int);
            break;
        case ScalarIndexKeyKind::Float: {
            double number = 0.0;
            std::memcpy(&number, &key_bits, sizeof(number));
            key_float.type = T_float;
            key_float.value = number;
            key = reinterpret_cast<value_t *>(&key_float);
            break;
        }
        case ScalarIndexKeyKind::Bool:
            key_bool.type = T_bool;
            key_bool.value = key_bits != 0;
            key = reinterpret_cast<value_t *>(&key_bool);
            break;
        case ScalarIndexKeyKind::Char:
            key_char.type = T_char;
            key_char.value = static_cast<unsigned int>(key_bits);
            key = reinterpret_cast<value_t *>(&key_char);
            break;
        case ScalarIndexKeyKind::Byte:
            key_byte.type = T_byte;
            key_byte.value = static_cast<unsigned int>(key_bits & 0xffu);
            key = reinterpret_cast<value_t *>(&key_byte);
            break;
        case ScalarIndexKeyKind::String:
            if (!key_string) {
                yyerror("invalid scalar index descriptor");
                return false;
            }
            key_text.type = T_string;
            key_text.value = const_cast<char *>(key_string);
            key = reinterpret_cast<value_t *>(&key_text);
            (void)key_len;
            break;
        default:
            yyerror("invalid scalar index descriptor");
            return false;
    }
    value_t *result = ski_vm_read_member_value(base->val, key, false);
    if (!result)
        return false;
    bool ok = false;
    switch (static_cast<std::uint8_t>(out_kind)) {
        case 1:
            if (result->type == T_int) {
                out_bits = static_cast<std::uint64_t>(
                    static_cast<std::int64_t>(
                        ((const int_value_t *)result)->value));
                ok = true;
            }
            break;
        case 2:
            if (result->type == T_float) {
                const double value = ((const float_value_t *)result)->value;
                std::memcpy(&out_bits, &value, sizeof(out_bits));
                ok = true;
            }
            break;
        case 3:
            if (result->type == T_bool) {
                out_bits = ((const bool_value_t *)result)->value ? 1 : 0;
                ok = true;
            }
            break;
        case 4:
            if (result->type == T_char) {
                out_bits = ((const char_value_t *)result)->value;
                ok = true;
            }
            break;
        case 5:
            if (result->type == T_byte) {
                out_bits = ((const byte_value_t *)result)->value;
                ok = true;
            }
            break;
        default:
            break;
    }
    freeval(result);
    if (!ok) {
        yyerror("internal scalar index result type mismatch");
        return false;
    }
    return true;
}

bool read_global_const_index_value(long long base_slot,
                                   const char *base_name,
                                   const value_t *key,
                                   std::uint8_t out_kind,
                                   std::uint64_t &out_bits) {
    if (!key)
        return false;
    std::uint8_t kind = 0;
    std::uint64_t bits = 0;
    const char *text = nullptr;
    std::size_t length = 0;
    switch (key->type) {
        case T_int:
            kind = static_cast<std::uint8_t>(ScalarIndexKeyKind::Int);
            bits = static_cast<std::uint64_t>(
                static_cast<std::int64_t>(((const int_value_t *)key)->value));
            break;
        case T_float: {
            kind = static_cast<std::uint8_t>(ScalarIndexKeyKind::Float);
            const double value = ((const float_value_t *)key)->value;
            std::memcpy(&bits, &value, sizeof(bits));
            break;
        }
        case T_bool:
            kind = static_cast<std::uint8_t>(ScalarIndexKeyKind::Bool);
            bits = ((const bool_value_t *)key)->value ? 1 : 0;
            break;
        case T_char:
            kind = static_cast<std::uint8_t>(ScalarIndexKeyKind::Char);
            bits = ((const char_value_t *)key)->value;
            break;
        case T_byte:
            kind = static_cast<std::uint8_t>(ScalarIndexKeyKind::Byte);
            bits = ((const byte_value_t *)key)->value;
            break;
        case T_string: {
            kind = static_cast<std::uint8_t>(ScalarIndexKeyKind::String);
            const string_value_t *str = (const string_value_t *)key;
            text = str->value ? str->value : "";
            length = std::strlen(text);
            break;
        }
        default:
            return false;
    }
    return read_global_const_index(base_slot, base_name, kind, bits, text,
                                   length, out_kind, out_bits);
}

bool read_struct_field_bits(const value_t *receiver, std::uint32_t field_index,
                            const char *field_name, std::uint8_t kind,
                            std::uint64_t &out_bits) {
    if (!receiver || receiver->type != T_struct || kind < 1 || kind > 5)
        return false;
    const struct_value_t *sv = (const struct_value_t *)receiver;
    if (!sv->def || !sv->payload ||
        field_index >= sv->payload->fields.size())
        return false;
    if (field_name && *field_name) {
        if (field_index >= sv->def->fields.size() ||
            sv->def->fields[field_index].name != field_name)
            return false;
    }
    const value_t *field = sv->payload->fields[field_index];
    if (!field)
        return false;
    switch (kind) {
        case 1:
            if (field->type != T_int)
                return false;
            out_bits = static_cast<std::uint64_t>(
                static_cast<std::int64_t>(
                    ((const int_value_t *)field)->value));
            return true;
        case 2:
            if (field->type != T_float)
                return false;
            {
                const double value = ((const float_value_t *)field)->value;
                std::memcpy(&out_bits, &value, sizeof(out_bits));
            }
            return true;
        case 3:
            if (field->type != T_bool)
                return false;
            out_bits = ((const bool_value_t *)field)->value ? 1 : 0;
            return true;
        case 4:
            if (field->type != T_char)
                return false;
            out_bits = ((const char_value_t *)field)->value;
            return true;
        case 5:
            if (field->type != T_byte)
                return false;
            out_bits = ((const byte_value_t *)field)->value;
            return true;
        default:
            return false;
    }
}

std::uint64_t pack_scalar_direct_signature(
    std::uint8_t return_kind,
    const std::vector<std::uint8_t> &param_kinds) {
    if (param_kinds.size() > 16)
        return 0;
    std::uint64_t packed = static_cast<std::uint64_t>(param_kinds.size());
    packed |= static_cast<std::uint64_t>(return_kind & 0x7u) << 8;
    for (std::size_t i = 0; i < param_kinds.size(); ++i)
        packed |= static_cast<std::uint64_t>(param_kinds[i] & 0x7u)
                  << (11 + i * 3);
    return packed;
}

bool unpack_scalar_direct_signature(
    std::uint64_t packed, std::uint8_t &return_kind,
    std::vector<std::uint8_t> &param_kinds) {
    const std::size_t count = static_cast<std::size_t>(packed & 0xffu);
    if (count > 16)
        return false;
    return_kind = static_cast<std::uint8_t>((packed >> 8) & 0x7u);
    param_kinds.resize(count);
    for (std::size_t i = 0; i < count; ++i)
        param_kinds[i] = static_cast<std::uint8_t>(
            (packed >> (11 + i * 3)) & 0x7u);
    return true;
}

} // namespace scalar
} // namespace ski
