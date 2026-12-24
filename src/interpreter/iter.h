#ifndef SKI_ITER_H
#define SKI_ITER_H

#include <vector>

struct value_t;

struct value_t *call_iter_builtin(
    int functype, const std::vector<struct value_t *> &args);

/* Native-AOT iteration bridge: open an iterator for any iterable value, pull
 * one owned item per call (returns 1 item, 0 done, -1 error), then close. */
void *native_iter_begin(void *iterable, long long two_vars);
long long native_iter_next(void *state, void **out_key, void **out_value);
void native_iter_end(void *state);
using native_iter_mark_fn = void (*)(void *, struct value_t *);
/* Root the values owned by an active native iterator during cycle GC. */
void native_iter_mark_roots(void *state, native_iter_mark_fn mark, void *ctx);

#endif
