#ifndef SKI_THREAD_MUTEX_H
#define SKI_THREAD_MUTEX_H

#include "valuetype.h"

#include <cstdint>
#include <vector>

namespace ski {
namespace thread_internal {

struct mutex_state;

/* std.thread.mutex(value) constructor. */
struct value_t *thread_mutex(
    const std::vector<struct value_t *> &args);

/* Capability handle helpers used by the Message handle path. */
bool is_mutex_handle_value(const struct value_t *value);
bool mutex_handle_id(struct value_t *value, uint64_t &id);
struct value_t *new_mutex_handle_value(uint64_t id);

/* Release mutexes still held by the exiting thread (best effort). */
void thread_mutex_cleanup();

} // namespace thread_internal
} // namespace ski

#endif
