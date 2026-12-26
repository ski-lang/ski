#include "vm.h"
#include "vm_internal.h"
#include "vm_config.h"
#include "vm_helpers.h"

#include "list_grow.h"
#include "string_grow.h"
#include "bytecode.h"
#include "builtin_ids.h"
#include "control_runtime.h"
#include "diagnostics.h"
#include "dict.h"
#include "eval_context.h"
#include "eval_helpers.h"
#include "fiber.h"
#include "gc.h"
#include "gc_roots.h"
#include "import_runtime.h"
#include "package.h"
#include "pattern.h"
#include "platform.h"
#include "runtime_state.h"
#include "refvalue.h"
#include "scopestack.h"
#include "structeval.h"
#include "structtype.h"
#include "symbol.h"
#include "task.h"
#include "unicode.h"
#include "value_ops.h"
#include "value_runtime.h"
#include "valuetype.h"
#include "vm_eval.h"
#include "vm_frame.h"
#include "vm_gc_roots.h"
#include "vm_slots.h"
#include "vm_state.h"
#include "vm_host.h"
#include "vm_host_calls.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "vm_executor.h"

using ski::bc::BytecodeIr;

namespace {

struct vm_module_guard {
    std::string previous_module;
    std::string previous_source;
    vm_module_guard(const std::string &module, const std::string &source)
        : previous_module(diag_current_package_name()),
          previous_source(diag_current_source_name()) {
        if (!module.empty())
            diag_set_package_name(module);
        if (!source.empty())
            diag_set_source_name(source);
    }
    ~vm_module_guard() {
        diag_set_package_name(previous_module);
        diag_set_source_name(previous_source);
    }
};

} // namespace

namespace ski {
namespace vm_exec {

value_t *execute_proto(const BytecodeIr &proto,
                       const ski::intrusive_ptr<function_def> &def) {
    if (ski::vm::aot_strict_vm_fallback(proto))
        return nullptr;
    if (vm_trace_enabled())
        std::fputs(ski::bc::disassemble(proto).c_str(), stderr);
    vm_module_guard module_guard(
        def && def->code ? def->code->package : std::string(),
        def && def->code ? def->code->source : std::string());
    Executor executor(proto, def);
    if (!executor.bind_entry_param_patterns())
        return NULL;
    return executor.run();
}

} // namespace vm_exec
} // namespace ski


value_t *ski_vm_execute_proto(
    const BytecodeIr &proto, const ski::intrusive_ptr<function_def> &def) {
    return ski::vm_exec::execute_proto(proto, def);
}

bool ski_vm_match_pattern_proto(
    const BytecodeIr &proto, uint32_t index, value_t *value,
    std::vector<pattern_binding> &bindings) {
    return ski::vm_exec::Executor::match_pattern_proto(proto, index, value, bindings);
}
