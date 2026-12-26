#ifndef _REFVALUE_H_
#define _REFVALUE_H_

#include "valuetype.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>

struct struct_def;
struct struct_payload;
struct type_constraint;

/*
 * A GC-managed object created by `ref T { ... }`.  Handles are ordinary
 * T_userdata values; the object itself lives in a thread-local registry that
 * the existing cycle collector marks and sweeps.
 */
struct ref_object {
    uint64_t id = 0;
    uint64_t generation = 0;
    /* Struct targets keep the field/method payload representation. */
    struct_def *def = nullptr;
    /* Interned instantiation of the target, or null when erased. */
    const struct type_instance *instance = nullptr;
    std::shared_ptr<struct_payload> payload;
    /* Non-struct targets (containers, scalars) are owned here. */
    struct value_t *value = nullptr;
    uint64_t gc_epoch = 0;
    bool swept = false;

    ~ref_object();
};

const struct native_type *ref_native_type();
const struct native_type *weak_native_type();

bool is_ref_value(const struct value_t *value);
bool is_weak_value(const struct value_t *value);
bool is_ref_like_value(const struct value_t *value);
const char *ref_transfer_guidance();

struct ref_object *ref_target(struct value_t *value);
struct_def *ref_value_def(const struct value_t *value);
/* Borrowed generic target for a ref to a non-struct value, or null. */
struct value_t *ref_generic_target(struct value_t *value);
/* Interned instantiation carried by a ref or weak handle, or null.  The
 * handle keeps it even after the target is gone. */
const struct type_instance *ref_value_instance(const struct value_t *value);
/* Record the instantiation on a ref or weak handle. */
void ref_set_instance(struct value_t *value,
                      const struct type_instance *instance);

struct value_t *new_ref_value(
    struct_def *def, const std::shared_ptr<struct_payload> &payload,
    const struct type_instance *instance = nullptr);
/*
 * Explicit `ref(expr)` conversion.  Accepts any value except strong refs,
 * weak refs, and null.  The source value is not consumed and the new ref gets
 * its own target.
 */
struct value_t *wrap_struct_as_ref(struct value_t *value);
/*
 * Apply target-type coercion before a store: struct -> ref for ref targets,
 * ref -> weak for weak targets, and struct -> ref when the existing value is
 * a ref (unannotated inferred ref variables).  Returns a value owned by the
 * caller; the input is released when a new wrapper is created.
 */
struct value_t *coerce_store_value(const struct type_constraint *type,
                                   struct value_t *current,
                                   struct value_t *value);
/* Fast store path used when static analysis proved the value already has the
 * target's exact closed runtime type.  Converts a const view copy back to a
 * mutable store view (COW); no type coercion or constraint check runs. */
struct value_t *coerce_store_exact(struct value_t *value);
/* Fast store path for an unconstrained (`any`) target slot.  It skips the
 * dead constraint checks but preserves the current-value ref storage rule
 * and COW thaw.  The stored variable may change runtime type freely. */
struct value_t *coerce_store_unconstrained(struct value_t *value,
                                           struct value_t *current);
/* Record the ref/weak target type of an inferred binding at definition. */
bool type_constraint_set_from_ref(struct type_constraint *type,
                                  const struct value_t *value);
struct value_t *new_weak_from_ref(struct value_t *value);
/* Key normalization for dict/set: a strong ref indexes as its target value.
 * Returns null for non-refs and dead refs; the result is owned. */
struct value_t *ref_key_target(const struct value_t *value);
/* Consumes `key` and returns the value to store: the target snapshot for a
 * strong ref with a live target, otherwise the original key. */
struct value_t *ref_key_stored(struct value_t *key);
/* Return coercion: a strong ref returned for a concrete named return type is
 * unwrapped to a target snapshot.  Other values are returned unchanged. */
struct value_t *coerce_return_ref(const struct type_constraint *type,
                                  struct value_t *value);
/* Complete return-boundary coercion: ref unwrapping plus scalar conversion.
 * Values already matching an immutable scalar return type bypass both checks. */
struct value_t *coerce_return_value(const struct type_constraint *ret,
                                    struct value_t *value);
/* True when two weak handles observe the same target generation. */
bool weak_value_same_target(const struct value_t *a,
                            const struct value_t *b);
/* Owned value used when iterating a strong ref: the target struct view or the
 * target value.  Returns null when the ref has no live target. */
struct value_t *ref_iteration_target(struct value_t *value);
/* Replace a strong ref with its iteration target.  Non-ref values are left
 * untouched.  Returns false after reporting an error. */
bool unwrap_ref_for_iteration(struct value_t *&value);
struct value_t *ref_upgrade(struct value_t *value);
struct value_t *ref_snapshot(struct value_t *value);
/* Replaces the whole target payload with a value-semantic copy. */
bool ref_replace_target(struct value_t *ref, struct value_t *value);

/* Called by runtime type checks when a weak field receives a strong ref. */
struct value_t *coerce_to_ref_type(const struct type_constraint *type,
                                   struct value_t *value);

/* GC integration.  The collector stamps objects with its epoch and calls
 * `mark` for every ordinary value field reachable through a strong ref. */
void gc_mark_ref_value(struct value_t *value, uint64_t epoch,
                       const std::function<void(struct value_t *)> &mark);
std::size_t gc_sweep_unmarked_refs(uint64_t epoch);
std::size_t gc_live_ref_count();
void gc_note_ref_allocation();
bool gc_ref_allocation_due(std::size_t threshold);
void gc_reset_ref_allocation_counter();
std::size_t *gc_ref_allocations_address();
/* Release any ref objects left alive at interpreter/thread shutdown. */
void ref_shutdown();

#endif
