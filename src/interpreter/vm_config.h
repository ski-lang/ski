#ifndef SKI_VM_CONFIG_H
#define SKI_VM_CONFIG_H

namespace ski {
namespace bc {
struct BytecodeIr;
}
namespace vm {

int vm_max_depth();
bool read_bool_env(const char *name, bool fallback);
bool vm_param_pool_enabled();
bool vm_slot_pool_enabled();
bool vm_scalar_fastpath_enabled();
bool vm_trace_enabled();
void ensure_stats_flags();
void ensure_runtime_flags();
bool vm_enabled_value();
/* True when SKI_VM_STRICT requests that any AST fallback be an error. */
bool vm_strict_enabled();
void vm_set_enabled_value(bool enabled);
void vm_set_stats_value(bool enabled);

/*
 * SKI_AOT_STRICT: report and return true when a BytecodeIr is about to run in the
 * VM while a native provider is active.  `SKI_AOT_STRICT=report` logs every
 * fallback and lets the VM continue, for corpus scans.
 */
bool aot_strict_vm_fallback(const ski::bc::BytecodeIr &proto);
/* Called by the native provider when its active provider changes. */
void aot_provider_note_active(bool active);

} // namespace vm
} // namespace ski

#endif
