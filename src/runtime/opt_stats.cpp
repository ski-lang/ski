#include "opt_stats.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ski {
namespace optstats {

namespace {

constexpr std::size_t kClassCount = 6;

bool env_enabled() {
    const char *raw = std::getenv("SKI_OPT_STATS");
    if (!raw || !*raw)
        return false;
    return std::strcmp(raw, "0") != 0 &&
           std::strcmp(raw, "false") != 0 &&
           std::strcmp(raw, "off") != 0 &&
           std::strcmp(raw, "no") != 0;
}



std::size_t class_index(TypeClass cls) {
    return static_cast<std::size_t>(cls);
}

struct ClassCounters {
    std::array<std::atomic<unsigned long long>, kClassCount> counts{};

    void note(TypeClass cls) {
        const std::size_t index = class_index(cls);
        if (index < counts.size())
            counts[index].fetch_add(1, std::memory_order_relaxed);
    }

    unsigned long long get(TypeClass cls) const {
        const std::size_t index = class_index(cls);
        return index < counts.size()
                   ? counts[index].load(std::memory_order_relaxed)
                   : 0;
    }
};

struct TypeStats {
    std::atomic<unsigned long long> infer_total{0};
    ClassCounters infer_classes;
    std::atomic<unsigned long long> bindings_total{0};
    std::atomic<unsigned long long> bindings_annotated{0};
    std::atomic<unsigned long long> bindings_implicit_any{0};
    std::atomic<unsigned long long> facts_total{0};
    std::atomic<unsigned long long> facts_proven{0};
    std::atomic<unsigned long long> inferred_returns{0};
    ClassCounters return_classes;
    std::atomic<unsigned long long> generic_calls{0};
    ClassCounters generic_call_classes;
    std::atomic<unsigned long long> narrow_include{0};
    std::atomic<unsigned long long> narrow_exclude{0};
    std::atomic<unsigned long long> narrow_changed{0};

    std::mutex map_mutex;
    std::unordered_map<std::string, unsigned long long> infer_by_kind;
    std::unordered_map<std::string, unsigned long long> any_by_kind;
};

struct IrStats {
    std::atomic<unsigned long long> type_units{0};
    std::atomic<unsigned long long> type_complete{0};
    std::atomic<unsigned long long> type_instructions{0};
    std::atomic<unsigned long long> type_analyzed{0};
    std::atomic<unsigned long long> type_scalar_valid_ops{0};
    std::atomic<unsigned long long> type_exact_facts{0};
    std::atomic<unsigned long long> type_dynamic_facts{0};
    std::atomic<unsigned long long> type_unknown_facts{0};
    std::mutex type_reason_mutex;
    std::unordered_map<std::string, unsigned long long> type_fallback_reasons;

    std::atomic<unsigned long long> units{0};
    std::atomic<unsigned long long> top_level{0};
    std::atomic<unsigned long long> functions{0};
    std::atomic<unsigned long long> eligible_functions{0};
    std::atomic<unsigned long long> ineligible_functions{0};
    std::atomic<unsigned long long> instructions{0};
    std::atomic<unsigned long long> eligible_instructions{0};
    std::atomic<unsigned long long> slots{0};
    std::atomic<unsigned long long> typed_slots{0};
    std::atomic<unsigned long long> plan_ops{0};
    std::atomic<unsigned long long> typed_ops{0};

    std::mutex reason_mutex;
    std::unordered_map<std::string, unsigned long long> fallback_reasons;
};

TypeStats g_type_stats;
IrStats g_ir_stats;

using CountPair = std::pair<std::string, unsigned long long>;

void print_sorted_map(const char *tag, const char *label,
                      const std::unordered_map<std::string,
                                               unsigned long long> &map) {
    if (map.empty()) {
        std::fprintf(stderr, "[%s] %s none\n", tag, label);
        return;
    }
    std::vector<CountPair> entries(map.begin(), map.end());
    std::sort(entries.begin(), entries.end(),
              [](const CountPair &a, const CountPair &b) {
                  if (a.second != b.second)
                      return a.second > b.second;
                  return a.first < b.first;
              });
    std::fprintf(stderr, "[%s] %s", tag, label);
    for (const auto &entry : entries) {
        std::fprintf(stderr, " %s=%llu", entry.first.c_str(),
                     entry.second);
    }
    std::fprintf(stderr, "\n");
}

void print_class_counts(const char *name, unsigned long long total,
                        const ClassCounters &classes) {
    std::fprintf(stderr,
                 "[type-stats] %s total=%llu concrete=%llu any=%llu "
                 "union=%llu typevar=%llu nullable=%llu other=%llu\n",
                 name, total, classes.get(TypeClass::Concrete),
                 classes.get(TypeClass::Any),
                 classes.get(TypeClass::Union),
                 classes.get(TypeClass::TypeVar),
                 classes.get(TypeClass::Nullable),
                 classes.get(TypeClass::Other));
}

} // namespace

bool enabled = env_enabled();

void note_infer_impl(const char *expr_kind, TypeClass cls) {
    g_type_stats.infer_total.fetch_add(1, std::memory_order_relaxed);
    g_type_stats.infer_classes.note(cls);
    const std::string key = expr_kind ? expr_kind : "other";
    std::lock_guard<std::mutex> lock(g_type_stats.map_mutex);
    ++g_type_stats.infer_by_kind[key];
    if (cls == TypeClass::Any)
        ++g_type_stats.any_by_kind[key];
}

void note_binding_impl(bool annotated, bool implicit_any) {
    g_type_stats.bindings_total.fetch_add(1, std::memory_order_relaxed);
    if (annotated)
        g_type_stats.bindings_annotated.fetch_add(
            1, std::memory_order_relaxed);
    if (implicit_any)
        g_type_stats.bindings_implicit_any.fetch_add(
            1, std::memory_order_relaxed);
}

void note_type_fact_impl(bool proven) {
    g_type_stats.facts_total.fetch_add(1, std::memory_order_relaxed);
    if (proven)
        g_type_stats.facts_proven.fetch_add(1, std::memory_order_relaxed);
}

void note_return_inference_impl(TypeClass cls) {
    g_type_stats.inferred_returns.fetch_add(1, std::memory_order_relaxed);
    g_type_stats.return_classes.note(cls);
}

void note_generic_call_impl(TypeClass cls) {
    g_type_stats.generic_calls.fetch_add(1, std::memory_order_relaxed);
    g_type_stats.generic_call_classes.note(cls);
}

void note_narrow_impl(bool include, bool changed) {
    if (include)
        g_type_stats.narrow_include.fetch_add(1, std::memory_order_relaxed);
    else
        g_type_stats.narrow_exclude.fetch_add(1, std::memory_order_relaxed);
    if (changed)
        g_type_stats.narrow_changed.fetch_add(1, std::memory_order_relaxed);
}

void note_ir_type_plan_impl(bool complete, const char *reason,
                            std::uint64_t instructions,
                            std::uint64_t analyzed,
                            std::uint64_t scalar_valid_ops,
                            std::uint64_t exact_facts,
                            std::uint64_t dynamic_facts,
                            std::uint64_t unknown_facts) {
    g_ir_stats.type_units.fetch_add(1, std::memory_order_relaxed);
    if (complete)
        g_ir_stats.type_complete.fetch_add(1, std::memory_order_relaxed);
    else {
        const std::string key = reason ? reason : "unknown";
        std::lock_guard<std::mutex> lock(g_ir_stats.type_reason_mutex);
        ++g_ir_stats.type_fallback_reasons[key];
    }
    g_ir_stats.type_instructions.fetch_add(instructions,
                                           std::memory_order_relaxed);
    g_ir_stats.type_analyzed.fetch_add(analyzed, std::memory_order_relaxed);
    g_ir_stats.type_scalar_valid_ops.fetch_add(
        scalar_valid_ops, std::memory_order_relaxed);
    g_ir_stats.type_exact_facts.fetch_add(exact_facts,
                                          std::memory_order_relaxed);
    g_ir_stats.type_dynamic_facts.fetch_add(dynamic_facts,
                                            std::memory_order_relaxed);
    g_ir_stats.type_unknown_facts.fetch_add(unknown_facts,
                                            std::memory_order_relaxed);
}

void note_scalar_plan_impl(bool top_level, bool eligible, const char *reason,
                           std::uint64_t instructions,
                           std::uint64_t eligible_instructions,
                           std::uint64_t slots, std::uint64_t typed_slots,
                           std::uint64_t plan_ops, std::uint64_t typed_ops) {
    g_ir_stats.units.fetch_add(1, std::memory_order_relaxed);
    if (top_level)
        g_ir_stats.top_level.fetch_add(1, std::memory_order_relaxed);
    else
        g_ir_stats.functions.fetch_add(1, std::memory_order_relaxed);
    if (eligible) {
        if (!top_level)
            g_ir_stats.eligible_functions.fetch_add(
                1, std::memory_order_relaxed);
        g_ir_stats.eligible_instructions.fetch_add(
            eligible_instructions, std::memory_order_relaxed);
    } else if (!top_level) {
        g_ir_stats.ineligible_functions.fetch_add(
            1, std::memory_order_relaxed);
        const std::string key = reason ? reason : "unknown";
        std::lock_guard<std::mutex> lock(g_ir_stats.reason_mutex);
        ++g_ir_stats.fallback_reasons[key];
    }
    g_ir_stats.instructions.fetch_add(instructions,
                                      std::memory_order_relaxed);
    g_ir_stats.slots.fetch_add(slots, std::memory_order_relaxed);
    g_ir_stats.typed_slots.fetch_add(typed_slots, std::memory_order_relaxed);
    g_ir_stats.plan_ops.fetch_add(plan_ops, std::memory_order_relaxed);
    g_ir_stats.typed_ops.fetch_add(typed_ops, std::memory_order_relaxed);
}

void report() {
    if (!enabled)
        return;
    static std::atomic<bool> reported{false};
    if (reported.exchange(true, std::memory_order_acq_rel))
        return;

    const unsigned long long infer_total =
        g_type_stats.infer_total.load(std::memory_order_relaxed);
    print_class_counts("infer", infer_total,
                       g_type_stats.infer_classes);
    const unsigned long long bindings_total =
        g_type_stats.bindings_total.load(std::memory_order_relaxed);
    const unsigned long long bindings_annotated =
        g_type_stats.bindings_annotated.load(std::memory_order_relaxed);
    std::fprintf(
        stderr,
        "[type-stats] bindings total=%llu annotated=%llu inferred=%llu "
        "implicit-any=%llu\n",
        bindings_total, bindings_annotated,
        bindings_total >= bindings_annotated
            ? bindings_total - bindings_annotated
            : 0,
        g_type_stats.bindings_implicit_any.load(std::memory_order_relaxed));
    const unsigned long long facts_total =
        g_type_stats.facts_total.load(std::memory_order_relaxed);
    const unsigned long long facts_proven =
        g_type_stats.facts_proven.load(std::memory_order_relaxed);
    std::fprintf(stderr,
                 "[type-stats] facts total=%llu proven=%llu hint=%llu\n",
                 facts_total, facts_proven,
                 facts_total >= facts_proven ? facts_total - facts_proven
                                             : 0);
    print_class_counts(
        "returns",
        g_type_stats.inferred_returns.load(std::memory_order_relaxed),
        g_type_stats.return_classes);
    print_class_counts(
        "generic-calls",
        g_type_stats.generic_calls.load(std::memory_order_relaxed),
        g_type_stats.generic_call_classes);
    std::fprintf(
        stderr,
        "[type-stats] narrowing include=%llu exclude=%llu changed=%llu\n",
        g_type_stats.narrow_include.load(std::memory_order_relaxed),
        g_type_stats.narrow_exclude.load(std::memory_order_relaxed),
        g_type_stats.narrow_changed.load(std::memory_order_relaxed));

    std::unordered_map<std::string, unsigned long long> infer_by_kind;
    std::unordered_map<std::string, unsigned long long> any_by_kind;
    {
        std::lock_guard<std::mutex> lock(g_type_stats.map_mutex);
        infer_by_kind = g_type_stats.infer_by_kind;
        any_by_kind = g_type_stats.any_by_kind;
    }
    print_sorted_map("type-stats", "infer-by-kind", infer_by_kind);
    print_sorted_map("type-stats", "any-by-kind", any_by_kind);

    const unsigned long long type_units =
        g_ir_stats.type_units.load(std::memory_order_relaxed);
    const unsigned long long type_complete =
        g_ir_stats.type_complete.load(std::memory_order_relaxed);
    std::fprintf(
        stderr,
        "[ir-types] units total=%llu complete=%llu incomplete=%llu\n",
        type_units, type_complete,
        type_units >= type_complete ? type_units - type_complete : 0);
    const unsigned long long type_instructions =
        g_ir_stats.type_instructions.load(std::memory_order_relaxed);
    const unsigned long long type_analyzed =
        g_ir_stats.type_analyzed.load(std::memory_order_relaxed);
    std::fprintf(
        stderr,
        "[ir-types] instructions total=%llu analyzed=%llu "
        "scalar-valid-ops=%llu\n",
        type_instructions, type_analyzed,
        g_ir_stats.type_scalar_valid_ops.load(std::memory_order_relaxed));
    std::fprintf(
        stderr,
        "[ir-types] operand-facts exact=%llu dynamic=%llu unknown=%llu\n",
        g_ir_stats.type_exact_facts.load(std::memory_order_relaxed),
        g_ir_stats.type_dynamic_facts.load(std::memory_order_relaxed),
        g_ir_stats.type_unknown_facts.load(std::memory_order_relaxed));

    std::unordered_map<std::string, unsigned long long> reasons;
    {
        std::lock_guard<std::mutex> lock(g_ir_stats.reason_mutex);
        reasons = g_ir_stats.fallback_reasons;
    }
    std::unordered_map<std::string, unsigned long long> type_reasons;
    {
        std::lock_guard<std::mutex> lock(g_ir_stats.type_reason_mutex);
        type_reasons = g_ir_stats.type_fallback_reasons;
    }
    std::fprintf(
        stderr,
        "[ir-stats] units total=%llu top-level=%llu functions=%llu\n",
        g_ir_stats.units.load(std::memory_order_relaxed),
        g_ir_stats.top_level.load(std::memory_order_relaxed),
        g_ir_stats.functions.load(std::memory_order_relaxed));
    std::fprintf(
        stderr,
        "[ir-stats] functions scalar-eligible=%llu ineligible=%llu\n",
        g_ir_stats.eligible_functions.load(std::memory_order_relaxed),
        g_ir_stats.ineligible_functions.load(std::memory_order_relaxed));
    std::fprintf(
        stderr,
        "[ir-stats] instructions total=%llu scalar-eligible=%llu\n",
        g_ir_stats.instructions.load(std::memory_order_relaxed),
        g_ir_stats.eligible_instructions.load(std::memory_order_relaxed));
    std::fprintf(
        stderr,
        "[ir-stats] slots total=%llu scalar-typed=%llu\n",
        g_ir_stats.slots.load(std::memory_order_relaxed),
        g_ir_stats.typed_slots.load(std::memory_order_relaxed));
    std::fprintf(
        stderr,
        "[ir-stats] scalar-ops total=%llu typed=%llu\n",
        g_ir_stats.plan_ops.load(std::memory_order_relaxed),
        g_ir_stats.typed_ops.load(std::memory_order_relaxed));
    print_sorted_map("ir-types", "fallback", type_reasons);
    print_sorted_map("ir-stats", "scalar-fallback", reasons);
}

} // namespace optstats
} // namespace ski
