#ifndef SKI_THREAD_CHANNEL_INTERNAL_H
#define SKI_THREAD_CHANNEL_INTERNAL_H

#include "valuetype.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

struct message_state {
    struct value_t *payload = nullptr;
    struct value_t *handles = nullptr;
    std::shared_ptr<std::atomic<bool>> canceled;

    ~message_state();
};

struct channel_waiter {
    std::condition_variable cv;
    std::atomic<bool> ready{false};
};

struct channel_state : std::enable_shared_from_this<channel_state> {
    explicit channel_state(long long cap) : capacity(cap) {}

    std::mutex mutex;
    std::condition_variable cv;
    std::deque<struct value_t *> queue;
    std::vector<channel_waiter *> recv_waiters;
    std::vector<channel_waiter *> send_waiters;
    std::vector<void *> recv_fiber_wakes;
    std::vector<void *> send_fiber_wakes;
    std::size_t recv_fiber_wake_cursor = 0;
    std::size_t send_fiber_wake_cursor = 0;
    long long capacity = 0;
    bool closed = false;
    long long total_sends = 0;
    long long total_recvs = 0;
    long long send_timeouts = 0;
    long long recv_timeouts = 0;

    ~channel_state();
};

struct endpoint_pair_state {
    std::shared_ptr<channel_state> parent_to_child;
    std::shared_ptr<channel_state> child_to_parent;
};

struct thread_endpoint_state
    : std::enable_shared_from_this<thread_endpoint_state> {
    std::shared_ptr<endpoint_pair_state> pair;
    bool parent = true;
    /* Stable id for weak capability handles stored in Message.handles. */
    uint64_t id = 0;

    const std::shared_ptr<channel_state> &out() const {
        return parent ? pair->parent_to_child : pair->child_to_parent;
    }
    const std::shared_ptr<channel_state> &in() const {
        return parent ? pair->child_to_parent : pair->parent_to_child;
    }
};

const struct native_type *thread_message_native_type();
const struct native_type *thread_endpoint_native_type();

void ensure_thread_value_roots();

void register_message_state(const std::shared_ptr<message_state> &state);
void register_channel_state(const std::shared_ptr<channel_state> &state);
void register_endpoint_pair_state(
    const std::shared_ptr<endpoint_pair_state> &state);
void register_endpoint_state(
    const std::shared_ptr<thread_endpoint_state> &state);

struct value_t *thread_debug_counts(
    const std::vector<struct value_t *> &args);


namespace ski {
namespace thread_internal {

enum class channel_recv_result {
    message,
    closed,
    timeout,
};

struct endpoint_link {
    std::shared_ptr<thread_endpoint_state> parent;
    std::shared_ptr<thread_endpoint_state> child;
};

std::shared_ptr<channel_state> make_channel_state(long long capacity);
void channel_close_state(const std::shared_ptr<channel_state> &state);

struct value_t *channel_send_value(
    const std::shared_ptr<channel_state> &state, struct value_t *message,
    bool blocking, long long timeout_ms = 0);
struct value_t *channel_recv_value(
    const std::shared_ptr<channel_state> &state, long long timeout_ms);
struct value_t *channel_recv_value_status(
    const std::shared_ptr<channel_state> &state, long long timeout_ms,
    channel_recv_result &result);
struct value_t *channel_try_recv_value(
    const std::shared_ptr<channel_state> &state);
bool channel_try_push(const std::shared_ptr<channel_state> &state,
                      struct value_t *message);
/* Pop one queued message without blocking; used by pool failure teardown. */
bool channel_take_queued_value(const std::shared_ptr<channel_state> &state,
                               struct value_t *&out);

struct value_t *copy_data_value(
    struct value_t *value, std::unordered_set<const void *> &visiting,
    std::string &error);
struct value_t *copy_handles_value(struct value_t *handles);

bool get_message_state(struct value_t *value,
                       std::shared_ptr<message_state> &state);
bool get_endpoint_state(struct value_t *value,
                        std::shared_ptr<thread_endpoint_state> &state);
struct value_t *new_endpoint_value(
    std::shared_ptr<thread_endpoint_state> state);
struct value_t *new_endpoint_handle_value(uint64_t id);

/* Recursively validate a value that may cross a thread boundary: no refs,
 * functions or native handles.  Used by Message payloads and thread mutex
 * values. */
bool validate_data_value(struct value_t *value,
                         std::unordered_set<const void *> &visiting,
                         std::string &error);
bool endpoint_handle_id(struct value_t *value, uint64_t &id);
bool is_endpoint_handle_value(const struct value_t *value);
const struct native_type *thread_endpoint_handle_native_type();
bool make_endpoint_link(long long capacity, endpoint_link &link);

struct value_t *make_message_owned(struct value_t *payload,
                                   struct value_t *handles);
void dict_set_owned(struct value_t *dict, const char *key,
                    struct value_t *value);
struct value_t *dict_get_handle(struct value_t *dict, const char *key);

bool callable_value(struct value_t *value);

std::shared_ptr<message_state> make_message_state();
struct value_t *new_message_value(std::shared_ptr<message_state> state);

struct value_t *thread_spawn(const std::vector<struct value_t *> &args);
struct value_t *thread_spawn_script(
    const std::vector<struct value_t *> &args);
struct value_t *thread_spawn_source(
    const std::vector<struct value_t *> &args);
struct value_t *thread_spawn_function(
    const std::vector<struct value_t *> &args);
struct value_t *thread_spawn_entry(
    const std::vector<struct value_t *> &args);
struct value_t *entry_encode(const std::vector<struct value_t *> &args);
struct value_t *entry_encode_value(
    const std::vector<struct value_t *> &args);
struct value_t *entry_decode_value(
    const std::vector<struct value_t *> &args);

struct value_t *pool_worker_call(
    struct value_t *callee, std::vector<struct value_t *> args);
struct value_t *pool_worker_call_builtin(
    int functype, const std::vector<struct value_t *> &args);
struct value_t *pool_worker_call_builtin_raw(
    int functype, const std::vector<struct value_t *> &args);

struct value_t *thread_pool(const std::vector<struct value_t *> &args);

struct value_t *thread_message_from(
    const std::vector<struct value_t *> &args);
struct value_t *thread_channel(long long capacity);

} // namespace thread_internal
} // namespace ski

#endif
