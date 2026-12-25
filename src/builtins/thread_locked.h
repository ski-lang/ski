#ifndef SKI_THREAD_LOCKED_H
#define SKI_THREAD_LOCKED_H

#include "valuetype.h"

#include <memory>
#include <vector>

namespace ski {
namespace thread_internal {

/* std.thread.Shared(value): immutable shared snapshot capability. */
struct value_t *thread_shared(
    const std::vector<struct value_t *> &args);

/* std.thread.Locked(value): explicit lock-protected shared data-only cell. */
struct value_t *thread_locked(
    const std::vector<struct value_t *> &args);

/* Release Locked cells still held by the exiting thread (best effort). */
void thread_locked_cleanup();

/* Strong capability helpers used by the Message handle descriptor path. */
bool shared_state_from_value(struct value_t *value,
                             std::shared_ptr<void> &state);
bool locked_state_from_value(struct value_t *value,
                             std::shared_ptr<void> &state);
struct value_t *new_shared_handle_value(std::shared_ptr<void> state);
struct value_t *new_locked_handle_value(std::shared_ptr<void> state);

} // namespace thread_internal
} // namespace ski

#endif
