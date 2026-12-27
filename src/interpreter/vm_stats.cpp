#include "vm_internal.h"
#include "vm_config.h"

#include "bytecode.h"
#include "platform.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

SKI_THREAD_LOCAL vm_stats_data vm_stats;
std::atomic<bool> vm_stats_enabled{false};

namespace {

std::mutex vm_stats_total_mutex;
vm_stats_data vm_stats_total;
SKI_THREAD_LOCAL bool vm_stats_merged = false;

void merge_vm_stats(vm_stats_data &target, const vm_stats_data &source) {
    target.statements_compiled += source.statements_compiled;
    target.statements_fallback += source.statements_fallback;
    target.functions_compiled += source.functions_compiled;
    target.functions_fallback += source.functions_fallback;
    target.jit_functions_compiled += source.jit_functions_compiled;
    target.jit_functions_declined += source.jit_functions_declined;
    target.jit_compile_failures += source.jit_compile_failures;
    target.jit_calls += source.jit_calls;
    target.jit_compile_ns += source.jit_compile_ns;
    for (const auto &entry : source.jit_decline_reasons)
        target.jit_decline_reasons[entry.first] += entry.second;
    target.instructions += source.instructions;
    target.calls += source.calls;
    target.fast_calls += source.fast_calls;
    target.tail_calls += source.tail_calls;
    target.fallback_calls += source.fallback_calls;
    target.name_ic_hits += source.name_ic_hits;
    target.name_ic_misses += source.name_ic_misses;
    target.member_ic_hits += source.member_ic_hits;
    target.member_ic_misses += source.member_ic_misses;
    target.index_ic_hits += source.index_ic_hits;
    target.index_ic_misses += source.index_ic_misses;
    target.max_depth = std::max(target.max_depth, source.max_depth);
    target.max_stack = std::max(target.max_stack, source.max_stack);
    target.max_handler_depth =
        std::max(target.max_handler_depth, source.max_handler_depth);
    target.max_defer_depth =
        std::max(target.max_defer_depth, source.max_defer_depth);
    target.max_iterator_depth =
        std::max(target.max_iterator_depth, source.max_iterator_depth);
    target.compile_ns += source.compile_ns;
    target.execute_ns += source.execute_ns;
    for (const auto &entry : source.fallback_reasons)
        target.fallback_reasons[entry.first] += entry.second;
    for (size_t i = 0; i < source.opcodes.size(); ++i)
        target.opcodes[i] += source.opcodes[i];
}

} // namespace

void ski_vm_stats_merge_thread() {
    if (vm_stats_merged)
        return;
    vm_stats_merged = true;
    std::lock_guard<std::mutex> lock(vm_stats_total_mutex);
    merge_vm_stats(vm_stats_total, vm_stats);
}

void ski_vm_stats_report() {
    ski::vm::ensure_stats_flags();
    const bool enabled = vm_stats_enabled;
    ski_vm_stats_merge_thread();
    std::lock_guard<std::mutex> lock(vm_stats_total_mutex);
    const vm_stats_data &stats = vm_stats_total;
    std::string coverage_path;
    if (platform_get_env("SKI_VM_COVERAGE_FILE", coverage_path) &&
        !coverage_path.empty()) {
        FILE *out = platform_open_file(coverage_path, "a");
        if (out) {
            for (size_t i = 0; i < stats.opcodes.size(); ++i) {
                if (stats.opcodes[i] == 0)
                    continue;
                std::fprintf(
                    out, "%zu %s %llu\n", i,
                    ski::bc::op_name(static_cast<ski::bc::Op>(i)),
                    (unsigned long long)stats.opcodes[i]);
            }
            std::fclose(out);
        }
    }
    if (!enabled)
        return;
    if (ski::vm::read_bool_env("SKI_VM_STATS_QUIET", false))
        return;
    std::fprintf(stderr,
                 "[vm-stats] statements compiled=%llu fallback=%llu\n",
                 (unsigned long long)stats.statements_compiled,
                 (unsigned long long)stats.statements_fallback);
    std::fprintf(stderr,
                 "[vm-stats] functions compiled=%llu fallback=%llu\n",
                 (unsigned long long)stats.functions_compiled,
                 (unsigned long long)stats.functions_fallback);
    std::fprintf(stderr,
                 "[vm-stats] jit compiled=%llu declined=%llu failed=%llu "
                 "calls=%llu compile_ms=%.3f\n",
                 (unsigned long long)stats.jit_functions_compiled,
                 (unsigned long long)stats.jit_functions_declined,
                 (unsigned long long)stats.jit_compile_failures,
                 (unsigned long long)stats.jit_calls,
                 (double)stats.jit_compile_ns / 1000000.0);
    if (!stats.jit_decline_reasons.empty()) {
        std::vector<std::pair<std::string, uint64_t>> reasons(
            stats.jit_decline_reasons.begin(),
            stats.jit_decline_reasons.end());
        std::sort(reasons.begin(), reasons.end(),
                  [](const std::pair<std::string, uint64_t> &a,
                     const std::pair<std::string, uint64_t> &b) {
                      return a.second > b.second;
                  });
        std::fprintf(stderr, "[vm-stats] jit declines");
        const size_t shown = std::min<size_t>(reasons.size(), 6);
        for (size_t i = 0; i < shown; ++i)
            std::fprintf(stderr, " %s=%llu", reasons[i].first.c_str(),
                         (unsigned long long)reasons[i].second);
        std::fprintf(stderr, "\n");
    }
    std::fprintf(stderr,
                 "[vm-stats] instructions=%llu calls=%llu fast=%llu "
                 "tail=%llu fallback=%llu\n",
                 (unsigned long long)stats.instructions,
                 (unsigned long long)stats.calls,
                 (unsigned long long)stats.fast_calls,
                 (unsigned long long)stats.tail_calls,
                 (unsigned long long)stats.fallback_calls);
    std::fprintf(stderr,
                 "[vm-stats] name-ic hits=%llu misses=%llu\n",
                 (unsigned long long)stats.name_ic_hits,
                 (unsigned long long)stats.name_ic_misses);
    std::fprintf(stderr,
                 "[vm-stats] member-ic hits=%llu misses=%llu\n",
                 (unsigned long long)stats.member_ic_hits,
                 (unsigned long long)stats.member_ic_misses);
    std::fprintf(stderr,
                 "[vm-stats] index-ic hits=%llu misses=%llu\n",
                 (unsigned long long)stats.index_ic_hits,
                 (unsigned long long)stats.index_ic_misses);
    std::fprintf(stderr,
                 "[vm-stats] max-depth=%llu max-stack=%llu "
                 "max-handler=%llu max-defer=%llu max-iterator=%llu\n",
                 (unsigned long long)stats.max_depth,
                 (unsigned long long)stats.max_stack,
                 (unsigned long long)stats.max_handler_depth,
                 (unsigned long long)stats.max_defer_depth,
                 (unsigned long long)stats.max_iterator_depth);
    std::fprintf(stderr,
                 "[vm-stats] compile=%.3fms execute=%.3fms\n",
                 (double)stats.compile_ns / 1000000.0,
                 (double)stats.execute_ns / 1000000.0);

    if (!stats.fallback_reasons.empty()) {
        std::vector<std::pair<std::string, uint64_t>> reasons;
        reasons.reserve(stats.fallback_reasons.size());
        for (const auto &entry : stats.fallback_reasons)
            reasons.push_back(entry);
        std::sort(reasons.begin(), reasons.end(),
                  [](const auto &a, const auto &b) {
                      if (a.second != b.second)
                          return a.second > b.second;
                      return a.first < b.first;
                  });
        for (const auto &entry : reasons)
            std::fprintf(stderr, "[vm-stats] fallback: %s=%llu\n",
                         entry.first.c_str(),
                         (unsigned long long)entry.second);
    }

    std::vector<std::pair<uint64_t, const char *>> top;
    for (size_t i = 0; i < stats.opcodes.size(); ++i) {
        if (stats.opcodes[i] != 0)
            top.emplace_back(stats.opcodes[i],
                             ski::bc::op_name(static_cast<ski::bc::Op>(i)));
    }
    std::sort(top.begin(), top.end(),
              [](const auto &a, const auto &b) {
                  return a.first > b.first;
              });
    std::fprintf(stderr, "[vm-stats] opcodes");
    size_t shown = top.size() < 10 ? top.size() : 10;
    for (size_t i = 0; i < shown; ++i)
        std::fprintf(stderr, " %s=%llu", top[i].second,
                     (unsigned long long)top[i].first);
    std::fprintf(stderr, "\n");
}
