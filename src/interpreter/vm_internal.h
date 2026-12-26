#ifndef SKI_VM_INTERNAL_H
#define SKI_VM_INTERNAL_H

#include "bytecode.h"
#include "pattern.h"
#include "valuetype.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

/*
 * Shared VM statistics.  The executor increments these counters; the bridge
 * owns compilation timing and fallback reporting.
 */
struct vm_stats_data {
    uint64_t statements_compiled = 0;
    uint64_t statements_fallback = 0;
    uint64_t functions_compiled = 0;
    uint64_t functions_fallback = 0;
    /* JIT coverage: distinct functions compiled / declined, and calls run
     * by compiled code.  Used when deciding whether JIT-on-by-default pays
     * off for real workloads. */
    uint64_t jit_functions_compiled = 0;
    uint64_t jit_functions_declined = 0;
    uint64_t jit_compile_failures = 0;
    uint64_t jit_calls = 0;
    /* Wall time spent inside the JIT compiler. */
    uint64_t jit_compile_ns = 0;
    /* Why functions were declined, one entry per distinct function. */
    std::unordered_map<std::string, uint64_t> jit_decline_reasons;
    uint64_t instructions = 0;
    uint64_t calls = 0;
    uint64_t fast_calls = 0;
    uint64_t tail_calls = 0;
    uint64_t fallback_calls = 0;
    uint64_t name_ic_hits = 0;
    uint64_t name_ic_misses = 0;
    uint64_t member_ic_hits = 0;
    uint64_t member_ic_misses = 0;
    uint64_t index_ic_hits = 0;
    uint64_t index_ic_misses = 0;
    uint64_t max_depth = 0;
    uint64_t max_stack = 0;
    uint64_t max_handler_depth = 0;
    uint64_t max_defer_depth = 0;
    uint64_t max_iterator_depth = 0;
    uint64_t compile_ns = 0;
    uint64_t execute_ns = 0;
    std::unordered_map<std::string, uint64_t> fallback_reasons;
    std::array<uint64_t, static_cast<size_t>(ski::bc::Op::Count)> opcodes{};
};

extern thread_local vm_stats_data vm_stats;
/* Shared, cheap hot-path flag; counters themselves stay thread-local. */
extern std::atomic<bool> vm_stats_enabled;
/* Merge the current thread's stats into the process-wide report total. */
void ski_vm_stats_merge_thread();

/* Executor entry points used by the AST/compiler bridge. */
struct value_t *ski_vm_execute_proto(
    const ski::bc::BytecodeIr &proto,
    const ski::intrusive_ptr<function_def> &def = nullptr);
bool ski_vm_match_pattern_proto(
    const ski::bc::BytecodeIr &proto, uint32_t index, struct value_t *value,
    std::vector<pattern_binding> &bindings);
/* Rebuild a function_code from an inline declaration function payload. */
std::shared_ptr<function_code> ski_vm_make_transferred_function_code(
    const struct thread_transfer_function &payload, std::string &error);
/* Already compiled body for a function, or null.  Unlike prepare, this never
 * triggers compilation and is safe on the hot call path. */
ski::bc::BytecodeIrPtr ski_vm_cached_function_body(
    const ski::intrusive_ptr<function_def> &def);
/* Borrowed cached BytecodeIr for a function_code; never compiles and stays valid
 * while the owning function_code lives. */
const ski::bc::BytecodeIr *ski_vm_cached_code_proto_raw(
    const function_code *code);
/* Already compiled BytecodeIr for a function_code, or null. */
ski::bc::BytecodeIrPtr ski_vm_cached_code_proto(
    const std::shared_ptr<function_code> &code);
/* Compiled default-argument Protos for a function_code (may be empty). */
std::vector<ski::bc::BytecodeIrPtr> ski_vm_default_protos(
    const function_code *code);
/* Compiled parameter-pattern metadata for a function_code, if present. */
bool ski_vm_cached_param_pattern_proto(
    const function_code *code, ski::bc::BytecodeIrPtr &proto,
    std::vector<std::uint32_t> &roots);
int ski_vm_max_depth();
void ski_vm_ensure_stats_flags();

/* Compile/cache a function body.  Implemented by vm_bridge.cpp. */
ski::bc::BytecodeIrPtr ski_vm_prepare_function_body(
    const ski::intrusive_ptr<function_def> &def);

/* Install the VM host services (idempotent).  Required before executing a
 * BytecodeIr outside the normal statement bridge. */
void ski_vm_ensure_host();

/* Encode/decode a standalone BytecodeIr graph, including inline function
 * payloads, for the bytecode cache.  Implemented by
 * thread_transfer_serialize.cpp. */
bool ski_vm_encode_proto_payload(const ski::bc::BytecodeIr &proto,
                                 std::string &bytes, std::string &error);
bool ski_vm_decode_proto_payload(std::string_view bytes,
                                 std::shared_ptr<ski::bc::BytecodeIr> &proto,
                                 std::string &error);
/* Thread-transfer codec helper; also linked in native-AOT runtimes so heap
 * comparators can be snapshotted. */
bool ski_vm_encode_thread_proto_payload(const ski::bc::BytecodeIr &proto,
                                        std::string &bytes,
                                        std::string &error);
bool ski_vm_decode_thread_proto_payload(std::string_view bytes,
                                        std::shared_ptr<ski::bc::BytecodeIr> &proto,
                                        std::string &error);

#endif
