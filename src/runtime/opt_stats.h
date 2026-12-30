#ifndef SKI_RUNTIME_OPT_STATS_H
#define SKI_RUNTIME_OPT_STATS_H

#include <cstddef>
#include <cstdint>

namespace ski {
namespace optstats {

/*
 * Opt-in type-inference / scalar-plan observability (SKI_OPT_STATS=1).
 * Disabled runs only check the cached `enabled` bool; all counters and maps
 * are populated only when explicitly requested.
 */
enum class TypeClass : std::uint8_t {
    Concrete = 0,
    Any,
    Union,
    TypeVar,
    Nullable,
    Other,
};

extern bool enabled;

void note_infer_impl(const char *expr_kind, TypeClass cls);
inline void note_infer(const char *expr_kind, TypeClass cls) {
    if (enabled)
        note_infer_impl(expr_kind, cls);
}

void note_binding_impl(bool annotated, bool implicit_any);
inline void note_binding(bool annotated, bool implicit_any) {
    if (enabled)
        note_binding_impl(annotated, implicit_any);
}

void note_type_fact_impl(bool proven);
inline void note_type_fact(bool proven) {
    if (enabled)
        note_type_fact_impl(proven);
}

void note_return_inference_impl(TypeClass cls);
inline void note_return_inference(TypeClass cls) {
    if (enabled)
        note_return_inference_impl(cls);
}

void note_generic_call_impl(TypeClass cls);
inline void note_generic_call(TypeClass cls) {
    if (enabled)
        note_generic_call_impl(cls);
}

void note_narrow_impl(bool include, bool changed);
inline void note_narrow(bool include, bool changed) {
    if (enabled)
        note_narrow_impl(include, changed);
}

void note_scalar_plan_impl(bool top_level, bool eligible, const char *reason,
                           std::uint64_t instructions,
                           std::uint64_t eligible_instructions,
                           std::uint64_t slots, std::uint64_t typed_slots,
                           std::uint64_t plan_ops, std::uint64_t typed_ops);
inline void note_scalar_plan(bool top_level, bool eligible,
                             const char *reason,
                             std::uint64_t instructions,
                             std::uint64_t eligible_instructions,
                             std::uint64_t slots, std::uint64_t typed_slots,
                             std::uint64_t plan_ops,
                             std::uint64_t typed_ops) {
    if (enabled)
        note_scalar_plan_impl(top_level, eligible, reason, instructions,
                              eligible_instructions, slots, typed_slots,
                              plan_ops, typed_ops);
}

void report();

} // namespace optstats
} // namespace ski

#endif
