#ifndef SKI_CYCLE_H
#define SKI_CYCLE_H

#include "valuetype.h"

#include <functional>
#include <unordered_set>
#include <vector>

/* Identify the shared payload of a container-like value. */
const void *value_payload(const struct value_t *v);

/* Visit every value directly owned by `v` (list items, dict entries,
 * struct/enum fields, deque entries, result sides, method receiver). */
void for_each_value_child(
    const struct value_t *v,
    const std::function<void(const struct value_t *)> &fn);

/* Allocation-free visitor used by the GC mark loop. */
using value_child_visit_fn = void (*)(void *ctx,
                                      const struct value_t *child);
void for_each_value_child_raw(const struct value_t *v,
                              value_child_visit_fn fn, void *ctx);

/* Whether `v` contains `target` through any nested container payload. */
bool value_reaches(const struct value_t *v, const void *target,
                   std::unordered_set<const void *> &visited);

/* Whether `v` reaches any of `targets`. */
bool value_reaches_any(const struct value_t *v,
                       const std::vector<const void *> &targets);

/* Single-target variant with heap-free visited tracking for shallow trees. */
bool value_reaches_single(const struct value_t *v, const void *target);

#endif
