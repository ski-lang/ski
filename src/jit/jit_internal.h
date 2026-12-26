#ifndef SKI_JIT_INTERNAL_H
#define SKI_JIT_INTERNAL_H

#include "bytecode.h"
#include "scopestack.h"
#include "symbol.h"

#include <cstdint>
#include <cstdlib>
#include <cstring>

/*
 * Small helpers shared by the JIT code generator and its runtime helper
 * translation unit.  They stay header-only so the helper ABI remains a
 * plain C-callable boundary.
 */
namespace ski {
namespace jit {
namespace internal {

inline bool read_bool_env(const char *name, bool fallback) {
    const char *value = std::getenv(name);
    if (!value || !*value)
        return fallback;
    if (std::strcmp(value, "0") == 0 || std::strcmp(value, "false") == 0 ||
        std::strcmp(value, "off") == 0 || std::strcmp(value, "no") == 0)
        return false;
    return true;
}

inline void unpack_loc(uint64_t packed, int &line, int &column) {
    line = static_cast<int>(packed >> 32);
    column = static_cast<int>(packed & 0xffffffffu);
}

/* Index-write helpers carry the direct-base `is_const` bit in the high bit of
 * the packed source location so they can report the same constant-target
 * diagnostic as the VM without widening the C helper ABI. */
constexpr uint64_t kJitWriteLocationConstBit = uint64_t(1) << 63;
constexpr int kJitIndexMetaLineShift = 32;
constexpr uint64_t kJitIndexMetaLineMask = (uint64_t(1) << 23) - 1;
constexpr int kJitIndexMetaFlagsShift = 55;
constexpr uint64_t kJitIndexMetaFlagsMask = (uint64_t(1) << 9) - 1;

/* Compact metadata for constant-key compound/inc-dec helpers: column (32
 * bits), line (23 bits), and 9 bits of operation/discard/base-const flags. */
inline uint64_t pack_index_meta_loc(int line, int column, uint16_t flags) {
    return static_cast<uint64_t>(static_cast<uint32_t>(column)) |
           ((static_cast<uint64_t>(line) & kJitIndexMetaLineMask)
            << kJitIndexMetaLineShift) |
           ((static_cast<uint64_t>(flags) & kJitIndexMetaFlagsMask)
            << kJitIndexMetaFlagsShift);
}

inline void unpack_index_meta_loc(uint64_t packed, int &line, int &column,
                                  uint16_t &flags) {
    column = static_cast<int>(packed & 0xffffffffu);
    line = static_cast<int>((packed >> kJitIndexMetaLineShift) &
                            kJitIndexMetaLineMask);
    flags = static_cast<uint16_t>(
        (packed >> kJitIndexMetaFlagsShift) & kJitIndexMetaFlagsMask);
}

inline void unpack_write_loc(uint64_t packed, int &line, int &column,
                             bool &base_is_const) {
    base_is_const = (packed & kJitWriteLocationConstBit) != 0;
    unpack_loc(packed & ~kJitWriteLocationConstBit, line, column);
}

inline symbol *resolve_global_symbol(uint32_t slot, const char *name) {
    if (!name)
        return nullptr;
    scope_context &scope = active_scope_context();
    if (slot < scope.global_slots.size()) {
        symbol *candidate = scope.global_slots[slot];
        if (candidate && candidate->name &&
            std::strcmp(candidate->name, name) == 0)
            return candidate;
    }
    if (symbol *found = lookupsym(name))
        return found;
    /*
     * Fibers/tasks may run with an isolated current scope whose chain does
     * not reach the script globals.  LOAD_GLOBAL names still have to resolve
     * against the global scope in that case.
     */
    if (scope.global_scope)
        return scope.global_scope->syms.find(name);
    return nullptr;
}

inline symbol *resolve_global_symbol(const ski::bc::BytecodeIr *proto,
                                     uint32_t slot, uint32_t name_index) {
    if (!proto || name_index >= proto->consts.size())
        return nullptr;
    return resolve_global_symbol(
        slot, proto->consts[name_index].name.c_str());
}

} // namespace internal
} // namespace jit
} // namespace ski

#endif
