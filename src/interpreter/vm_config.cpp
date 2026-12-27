#include "vm_config.h"

#include "vm.h"
#include "vm_internal.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace ski {
namespace vm {

namespace {

SKI_THREAD_LOCAL int vm_enabled_state = -1;
SKI_THREAD_LOCAL int vm_max_depth_state = -1;
SKI_THREAD_LOCAL int vm_stats_state = -1;
SKI_THREAD_LOCAL bool vm_trace_state = false;
SKI_THREAD_LOCAL bool vm_trace_initialized = false;
SKI_THREAD_LOCAL int vm_param_pool_state = -1;
SKI_THREAD_LOCAL int vm_slot_pool_state = -1;
SKI_THREAD_LOCAL int vm_scalar_fastpath_state = -1;
SKI_THREAD_LOCAL bool aot_provider_active = false;
SKI_THREAD_LOCAL int aot_strict_state = -1; /* 0 off, 1 error, 2 report */

} // namespace

int vm_max_depth() {
    if (vm_max_depth_state < 0) {
        const char *value = std::getenv("SKI_VM_MAX_DEPTH");
        int parsed = value ? std::atoi(value) : 0;
        vm_max_depth_state = parsed > 0 ? parsed : 1000;
    }
    return vm_max_depth_state;
}

bool read_bool_env(const char *name, bool fallback) {
    const char *value = std::getenv(name);
    if (!value || !*value)
        return fallback;
    if (std::strcmp(value, "0") == 0 || std::strcmp(value, "false") == 0 ||
        std::strcmp(value, "off") == 0 || std::strcmp(value, "no") == 0)
        return false;
    return true;
}

/*
 * These switches are consulted on every VM call.  Cache them: getenv is
 * cheap on POSIX but surprisingly expensive in the Windows CRT, where it
 * dominated faster call-heavy benchmarks.
 */
bool vm_param_pool_enabled() {
    if (vm_param_pool_state < 0)
        vm_param_pool_state =
            read_bool_env("SKI_VM_PARAM_POOL", true) ? 1 : 0;
    return vm_param_pool_state != 0;
}

bool vm_slot_pool_enabled() {
    if (vm_slot_pool_state < 0)
        vm_slot_pool_state =
            read_bool_env("SKI_VM_SLOT_POOL", true) ? 1 : 0;
    return vm_slot_pool_state != 0;
}

bool vm_scalar_fastpath_enabled() {
    if (vm_scalar_fastpath_state < 0)
        vm_scalar_fastpath_state =
            (read_bool_env("SKI_SCALAR_FASTPATH", true) &&
             read_bool_env("SKI_VM_SCALAR_FASTPATH", true))
                ? 1
                : 0;
    return vm_scalar_fastpath_state != 0;
}

bool vm_trace_enabled() {
    ensure_runtime_flags();
    return vm_trace_state;
}

void ensure_stats_flags() {
    if (vm_stats_state < 0)
        vm_stats_state = read_bool_env("SKI_VM_STATS", false) ? 1 : 0;
    vm_stats_enabled = vm_stats_state != 0;
}

void ensure_runtime_flags() {
    ensure_stats_flags();
#ifdef SKI_VM_ONLY
    vm_enabled_state = 1;
#else
    if (vm_enabled_state < 0)
        vm_enabled_state = read_bool_env("SKI_VM", true) ? 1 : 0;
#endif
    if (!vm_trace_initialized) {
        vm_trace_state = read_bool_env("SKI_VM_TRACE", false);
        vm_trace_initialized = true;
    }
}

bool vm_enabled_value() {
    ensure_runtime_flags();
    return vm_enabled_state != 0;
}

bool vm_strict_enabled() {
    if (!vm_enabled_value())
        return false;
    static SKI_THREAD_LOCAL int strict_state = -1;
    if (strict_state < 0)
        strict_state = read_bool_env("SKI_VM_STRICT", false) ? 1 : 0;
    return strict_state != 0;
}

bool aot_strict_vm_fallback(const ski::bc::BytecodeIr &ir) {
    if (!aot_provider_active)
        return false;
    if (aot_strict_state < 0) {
        const char *value = std::getenv("SKI_AOT_STRICT");
        /* Native images must not silently fall back to the VM.  The
         * `report` value remains available for the strict corpus scanner,
         * which explicitly opts into logging and continuing through the VM. */
        if (value && std::strcmp(value, "report") == 0)
            aot_strict_state = 2;
        else
            aot_strict_state = 1;
    }
    if (aot_strict_state == 0)
        return false;
    const std::string &name = ir.name.empty() ? std::string("<top>")
                                                : ir.name;
    if (aot_strict_state == 2) {
        std::fprintf(stderr, "[aot-strict] %s::%s@%d executed by the VM\n",
                     ir.package.empty() ? "<entry>"
                                           : ir.package.c_str(),
                     name.c_str(), ir.def_line);
        return false;
    }
    yyerror("AOT strict mode: BytecodeIr %s executed by the VM", name.c_str());
    return true;
}

void aot_provider_note_active(bool active) { aot_provider_active = active; }

void vm_set_enabled_value(bool enabled) {
    ensure_runtime_flags();
#ifdef SKI_VM_ONLY
    (void)enabled;
    vm_enabled_state = 1;
#else
    vm_enabled_state = enabled ? 1 : 0;
#endif
}

void vm_set_stats_value(bool enabled) {
    ensure_runtime_flags();
    vm_stats_state = enabled ? 1 : 0;
    vm_stats_enabled = enabled;
}

} // namespace vm
} // namespace ski

int ski_vm_max_depth() {
    return ski::vm::vm_max_depth();
}

void ski_vm_ensure_stats_flags() {
    ski::vm::ensure_stats_flags();
}

bool ski_vm_enabled() {
    return ski::vm::vm_enabled_value();
}

void ski_vm_set_enabled(bool enabled) {
    ski::vm::vm_set_enabled_value(enabled);
}

void ski_vm_set_stats(bool enabled) {
    ski::vm::vm_set_stats_value(enabled);
}
