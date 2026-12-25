#include "thread_channel.h"
#include "thread_channel_internal.h"

#include "builtin_ids.h"
#include "builtins.h"
#include "dict.h"
#include "error_report.h"
#include "eval.h"
#include "eval_context.h"
#include "event_loop.h"
#include "fiber.h"
#include "gc.h"
#include "gc_roots.h"
#include "image_store.h"
#include "native_async.h"
#include "native_provider.h"
#include "os_info_builtin.h"
#include "package.h"
#include "parser_lock.h"
#include "path.h"
#include "platform.h"
#include "refvalue.h"
#include "runtime_context.h"
#include "runtime_state.h"
#include "scopestack.h"
#include "std_namespace.h"
#include "structtype.h"
#include "symbol.h"
#include "task.h"
#include "vm.h"
#ifdef SKI_ENABLE_FFI
#include "ffi_module.h"
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

namespace ski {
namespace thread_internal {

struct pool_state;
struct future_state;

enum class worker_status {
    starting,
    alive,
    dead,
};

struct pool_worker_slot {
    worker_status status = worker_status::starting;
    long long restarts = 0;
};

struct pool_state : std::enable_shared_from_this<pool_state> {
    std::shared_ptr<channel_state> jobs;
    /* Every worker generation, joined when the pool shuts down. */
    std::vector<std::thread> threads;
    std::vector<std::unique_ptr<pool_worker_slot>> workers;
    std::mutex mutex;
    std::mutex threads_mutex;
    std::condition_variable cv;
    size_t size = 0;
    size_t ready = 0;
    std::string script;
    std::string entry = "handle";
    std::string startup_error;
    bool closing = false;
    bool joined = false;
    bool unavailable = false;
    bool worker_vm = false;
    long long restart_limit = 0;
    long long submitted = 0;
    long long completed = 0;
    long long failed = 0;
    long long active = 0;

    bool all_workers_dead_locked() const {
        if (workers.empty())
            return true;
        for (const auto &worker : workers) {
            if (worker->status != worker_status::dead)
                return false;
        }
        return true;
    }

    void join_workers() {
        for (;;) {
            std::vector<std::thread> pending;
            {
                std::lock_guard<std::mutex> lock(threads_mutex);
                pending.swap(threads);
            }
            if (pending.empty())
                break;
            for (std::thread &thread : pending) {
                if (thread.joinable())
                    thread.join();
            }
            std::lock_guard<std::mutex> lock(threads_mutex);
            if (threads.empty())
                break;
        }
    }

    ~pool_state() {
        {
            std::lock_guard<std::mutex> lock(mutex);
            closing = true;
        }
        if (jobs)
            channel_close_state(jobs);
        join_workers();
    }
};

struct future_state : std::enable_shared_from_this<future_state> {
    std::shared_ptr<thread_endpoint_state> reply;
    /* Keep the injected child endpoint alive while Message.handles only
     * carries a weak capability id. */
    std::shared_ptr<thread_endpoint_state> reply_peer;
    std::shared_ptr<std::atomic<bool>> canceled =
        std::make_shared<std::atomic<bool>>(false);
};

extern const struct native_type kPoolType;
extern const struct native_type kFutureType;

struct value_t *new_pool_value(std::shared_ptr<pool_state> state) {
    return newuserdataval(&kPoolType, std::move(state));
}

struct value_t *new_future_value(std::shared_ptr<future_state> state) {
    return newuserdataval(&kFutureType, std::move(state));
}

struct value_t *pool_worker_call(
    struct value_t *callee, std::vector<struct value_t *> args) {
    return call_value_args(callee, std::move(args));
}

struct value_t *pool_worker_call_builtin(
    int functype, const std::vector<struct value_t *> &args) {
    return call_builtin(functype, args);
}

struct value_t *pool_worker_call_builtin_raw(
    int functype, const std::vector<struct value_t *> &args) {
    return call_builtin_raw(functype, args);
}

bool callable_value(struct value_t *value) {
    if (!value)
        return false;
    return value->type == T_func || value->type == T_builtin ||
           value->type == T_method || value->type == T_native;
}

bool load_worker_script(pool_state &pool, struct value_t *&handler,
                        std::string &error) {
    handler = nullptr;
    package_configure(pool.script, {});
    if (!parse_worker_source(pool.script, error))
        return false;
    handler = lookup_global_symbol(pool.entry.c_str());
    if (!callable_value(handler)) {
        error = "worker entry function not found: " + pool.entry;
        return false;
    }
    return true;
}

void send_worker_error(
    const std::shared_ptr<thread_endpoint_state> &reply,
    const char *kind, const std::string &reason) {
    if (!reply)
        return;
    struct value_t *envelope = (struct value_t *)newdictval();
    dict_append_item((struct dict_value_t *)envelope, newstrval("ok"),
                     newboolval(false));
    dict_append_item((struct dict_value_t *)envelope, newstrval("error"),
                     newerrorval(kind ? kind : "thread.worker_crashed",
                                 reason));
    struct value_t *message =
        make_message_owned(envelope, (struct value_t *)newdictval());
    channel_try_push(reply->out(), message);
    freeval(message);
}

void send_worker_crash(
    const std::shared_ptr<thread_endpoint_state> &reply,
    const std::string &reason) {
    send_worker_error(reply, "thread.worker_crashed", reason);
}

bool publish_worker_exit(pool_state *pool, size_t slot_index, bool crashed,
                         bool &restart) {
    std::lock_guard<std::mutex> lock(pool->mutex);
    pool_worker_slot &slot = *pool->workers[slot_index];
    slot.status = worker_status::dead;
    if (pool->ready > 0)
        --pool->ready;
    if (crashed && !pool->closing &&
        pool->restart_limit > slot.restarts) {
        ++slot.restarts;
        slot.status = worker_status::starting;
        restart = true;
    }
    if (!pool->closing && pool->all_workers_dead_locked() &&
        !pool->unavailable) {
        pool->unavailable = true;
        return true;
    }
    return false;
}

void fail_queued_pool_jobs(pool_state &pool) {
    for (;;) {
        struct value_t *job = nullptr;
        if (!channel_take_queued_value(pool.jobs, job) || !job)
            break;
        std::shared_ptr<message_state> message;
        message_handle_descriptor reply_descriptor;
        if (get_message_state(job, message) &&
            get_message_handle(message, "reply", reply_descriptor)) {
            struct value_t *reply_value =
                materialize_message_handle(reply_descriptor);
            std::shared_ptr<thread_endpoint_state> reply;
            bool resolved = reply_value &&
                            get_endpoint_state(reply_value, reply);
            freeval(reply_value);
            if (resolved)
                send_worker_error(reply, "thread.pool_failed",
                                  "all workers have exited");
        }
        freeval(job);
    }
}

void spawn_worker_thread(pool_state *pool, size_t slot_index);

void worker_thread_main(
    pool_state *pool, size_t slot_index,
    std::shared_ptr<const thread_env_snapshot> env_snapshot,
    ski::aot::native_provider *native_provider,
    const ski::bc::store::application_image *active_image) {
    thread_env_install(env_snapshot);
    if (active_image)
        ski::bc::store::install_active_image(*active_image);
    ski::aot::set_active_native_provider(native_provider);
    std::string error;
    thread_worker_begin(pool->worker_vm, error);

    struct value_t *handler = nullptr;
    bool loaded = false;
    bool crashed = false;
    bool restart = false;
    bool exit_published = false;
    bool became_unavailable = false;
    std::string crash_reason;
    std::shared_ptr<thread_endpoint_state> crash_reply;
    try {
        loaded = load_worker_script(*pool, handler, error);
    } catch (const std::exception &e) {
        error = e.what();
        crash_reason = error;
        crashed = true;
    } catch (...) {
        error = "worker startup failed";
        crash_reason = error;
        crashed = true;
    }

    {
        std::lock_guard<std::mutex> lock(pool->mutex);
        pool_worker_slot &slot = *pool->workers[slot_index];
        if (loaded) {
            slot.status = worker_status::alive;
        } else {
            slot.status = worker_status::dead;
            if (!crashed)
                pool->startup_error = error;
        }
        ++pool->ready;
    }
    pool->cv.notify_all();

    /* The worker loop owns the handler outside any interpreter frame.  Tear
     * the guard down explicitly before thread_worker_end() destroys this
     * thread's eval context. */
    auto roots = std::make_unique<gc_root_scope>(active_scope_context());
    roots->add(handler);

    if (loaded) {
        for (;;) {
            struct value_t *job = channel_recv_value(pool->jobs, 0);
            if (!job)
                break;
            if (job->type == T_null) {
                freeval(job);
                break;
            }
            std::shared_ptr<message_state> message;
            if (!get_message_state(job, message)) {
                freeval(job);
                continue;
            }
            if (message->canceled && message->canceled->load()) {
                freeval(job);
                continue;
            }
            struct value_t *payload = nullptr;
            std::string decode_error;
            if (!decode_message_payload(message, payload, decode_error)) {
                std::lock_guard<std::mutex> lock(pool->mutex);
                ++pool->failed;
                freeval(job);
                continue;
            }
            if (message->canceled && message->canceled->load()) {
                freeval(payload);
                freeval(job);
                continue;
            }

            message_handle_descriptor reply_descriptor;
            struct value_t *reply_value = nullptr;
            std::shared_ptr<thread_endpoint_state> reply;
            if (!get_message_handle(message, "reply", reply_descriptor) ||
                !(reply_value =
                      materialize_message_handle(reply_descriptor)) ||
                !get_endpoint_state(reply_value, reply)) {
                freeval(reply_value);
                freeval(payload);
                freeval(job);
                continue;
            }
            freeval(reply_value);

            {
                std::lock_guard<std::mutex> lock(pool->mutex);
                ++pool->active;
            }
            bool job_crashed = false;
            try {
                eval_capture_snapshot snapshot;
                eval_capture_begin(snapshot);
                struct value_t *result =
                    ski_call_function(handler, {payload});
                payload = nullptr;
                if (result && is_task_value(result)) {
                    task_ptr task;
                    if (get_task_value(result, task)) {
                        freeval(result);
                        result = fiber_await_task(task);
                    }
                }
                eval_capture_result captured = eval_capture_end(snapshot);

                struct value_t *envelope = (struct value_t *)newdictval();
                bool ok = !captured.failed && result;
                if (ok) {
                    std::unordered_set<const void *> visiting;
                    std::string copy_error;
                    struct value_t *safe =
                        copy_data_value(result, visiting, copy_error);
                    freeval(result);
                    result = nullptr;
                    if (!safe) {
                        ok = false;
                        dict_append_item(
                            (struct dict_value_t *)envelope,
                            newstrval("ok"), newboolval(false));
                        dict_append_item(
                            (struct dict_value_t *)envelope,
                            newstrval("error"),
                            newerrorval("thread", copy_error));
                    } else {
                        dict_append_item(
                            (struct dict_value_t *)envelope,
                            newstrval("ok"), newboolval(true));
                        dict_append_item(
                            (struct dict_value_t *)envelope,
                            newstrval("value"), safe);
                    }
                } else {
                    struct value_t *err = captured.error;
                    captured.error = nullptr;
                    if (!err)
                        err = newerrorval("worker", "worker handler failed");
                    dict_append_item((struct dict_value_t *)envelope,
                                     newstrval("ok"), newboolval(false));
                    dict_append_item((struct dict_value_t *)envelope,
                                     newstrval("error"), err);
                    freeval(result);
                }

                struct value_t *reply_message =
                    make_message_owned(envelope,
                                       (struct value_t *)newdictval());
                channel_try_push(reply->out(), reply_message);
                freeval(reply_message);

                {
                    std::lock_guard<std::mutex> lock(pool->mutex);
                    if (ok)
                        ++pool->completed;
                    else
                        ++pool->failed;
                }
                freeval(captured.error);
            } catch (const std::exception &e) {
                job_crashed = true;
                crashed = true;
                crash_reason = e.what();
                crash_reply = reply;
                {
                    std::lock_guard<std::mutex> lock(pool->mutex);
                    ++pool->failed;
                }
                became_unavailable =
                    publish_worker_exit(pool, slot_index, true, restart);
                exit_published = true;
            } catch (...) {
                job_crashed = true;
                crashed = true;
                crash_reason = "unknown worker exception";
                crash_reply = reply;
                {
                    std::lock_guard<std::mutex> lock(pool->mutex);
                    ++pool->failed;
                }
                became_unavailable =
                    publish_worker_exit(pool, slot_index, true, restart);
                exit_published = true;
            }
            {
                std::lock_guard<std::mutex> lock(pool->mutex);
                if (pool->active > 0)
                    --pool->active;
            }
            freeval(job);
            if (job_crashed) {
                crashed = true;
                break;
            }

            /*
             * The worker loop is a host loop, not a top-level statement: the
             * parser-driven collection hook never runs here.  Release the
             * job's native handle wrappers first, then collect closure/ref
             * cycles accumulated by completed jobs instead of waiting for
             * pool shutdown.
             */
            reply.reset();
            message.reset();
            gc_safepoint(active_scope_context());
            maybe_collect_cycles();
        }
    }

    if (!exit_published) {
        became_unavailable =
            publish_worker_exit(pool, slot_index, crashed, restart);
    }

    if (restart) {
        try {
            spawn_worker_thread(pool, slot_index);
        } catch (const std::exception &) {
            std::lock_guard<std::mutex> lock(pool->mutex);
            pool->workers[slot_index]->status = worker_status::dead;
            if (!pool->closing && pool->all_workers_dead_locked() &&
                !pool->unavailable) {
                pool->unavailable = true;
                became_unavailable = true;
            }
        }
    }

    /* Publish the crash reply only after the slot's final state (and any
     * replacement worker) is visible, so a waiter that immediately submits
     * another job observes consistent pool availability. */
    if (became_unavailable)
        fail_queued_pool_jobs(*pool);
    if (crash_reply) {
        send_worker_crash(crash_reply, crash_reason);
        crash_reply.reset();
    }

    roots.reset();
    thread_worker_end();
}

void spawn_worker_thread(pool_state *pool, size_t slot_index) {
    std::thread thread(worker_thread_main, pool, slot_index,
                       thread_env_capture(),
                       ski::aot::active_native_provider(),
                       ski::bc::store::active_image());
    std::lock_guard<std::mutex> lock(pool->threads_mutex);
    pool->threads.push_back(std::move(thread));
}

bool pool_submit_raw(pool_state &pool, struct value_t *value,
                     long long timeout_ms,
                     std::shared_ptr<future_state> &future,
                     std::string &error) {
    {
        std::lock_guard<std::mutex> lock(pool.mutex);
        if (pool.closing) {
            error = "thread.closed: pool is closed";
            return false;
        }
        if (pool.unavailable || pool.all_workers_dead_locked()) {
            pool.unavailable = true;
            error = "thread.pool_failed: all workers have exited";
            return false;
        }
    }

    std::shared_ptr<message_state> source;
    message_payload_snapshot snapshot;
    message_handles handles;

    if (get_message_state(value, source)) {
        snapshot = source->payload_snapshot;
        if (!snapshot) {
            error = "invalid Message payload snapshot";
            return false;
        }
        handles = source->handles;
    } else {
        if (!encode_message_payload_snapshot(value, snapshot, error))
            return false;
        handles = std::make_shared<message_handle_map>();
    }

    endpoint_link reply_link;
    if (!make_endpoint_link(1, reply_link))
        return false;
    message_handle_descriptor reply_descriptor;
    reply_descriptor.kind = message_handle_kind::endpoint;
    reply_descriptor.id = reply_link.child->id;
    std::shared_ptr<thread_endpoint_state> reply_peer = reply_link.child;
    handles = with_message_handle(handles, "reply", reply_descriptor);

    auto canceled = std::make_shared<std::atomic<bool>>(false);
    struct value_t *message =
        new_message_from_snapshot(std::move(snapshot), std::move(handles));
    if (!message) {
        error = "cannot allocate thread job message";
        return false;
    }
    std::shared_ptr<message_state> message_state;
    if (get_message_state(message, message_state))
        message_state->canceled = canceled;
    struct value_t *sent =
        channel_send_value(pool.jobs, message, true, timeout_ms);
    freeval(message);
    if (!sent) {
        if (error.empty())
            error = "thread.timeout: pool submit timed out";
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(pool.mutex);
        if (pool.unavailable) {
            error = "thread.pool_failed: all workers have exited";
            return false;
        }
        ++pool.submitted;
    }
    future = std::make_shared<future_state>();
    future->reply = std::move(reply_link.parent);
    future->reply_peer = std::move(reply_peer);
    future->canceled = canceled;
    return true;
}

struct value_t *pool_submit(pool_state &pool, struct value_t *value,
                            long long timeout_ms) {
    std::shared_ptr<future_state> future;
    std::string error;
    if (!pool_submit_raw(pool, value, timeout_ms, future, error)) {
        yyerror("%s", error.c_str());
        return nullptr;
    }
    return new_future_value(std::move(future));
}

thread_future_status future_wait_raw(future_state &future,
                                     long long timeout_ms,
                                     struct value_t *&payload,
                                     std::string &error) {
    payload = nullptr;
    if (future.canceled->load())
        return thread_future_status::canceled;

    channel_recv_result result = channel_recv_result::closed;
    struct value_t *message = nullptr;
    {
        /* Waiting for a pool result may involve a crash-restarted worker
         * parsing its entry script; release parser locks while blocked. */
        parser_lock_suspend parse_suspend;
        message = channel_recv_value_status(future.reply->in(), timeout_ms,
                                            result);
    }
    if (future.canceled->load()) {
        freeval(message);
        return thread_future_status::canceled;
    }
    if (result == channel_recv_result::timeout) {
        freeval(message);
        return thread_future_status::pending;
    }
    if (!message || message->type == T_null) {
        freeval(message);
        return thread_future_status::closed;
    }
    std::shared_ptr<message_state> state;
    if (!get_message_state(message, state)) {
        freeval(message);
        error = "invalid future reply";
        return thread_future_status::closed;
    }
    std::string decode_error;
    if (!decode_message_payload(state, payload, decode_error)) {
        freeval(message);
        error = decode_error;
        return thread_future_status::closed;
    }
    freeval(message);
    return thread_future_status::ready;
}

struct value_t *future_wait(struct future_state &future,
                            long long timeout_ms) {
    struct value_t *payload = nullptr;
    std::string error;
    thread_future_status status =
        future_wait_raw(future, timeout_ms, payload, error);
    if (status == thread_future_status::canceled) {
        freeval(payload);
        yyerror("thread.cancelled: future was canceled");
        return nullptr;
    }
    if (status == thread_future_status::pending) {
        yyerror("thread.timeout: future wait timed out");
        return nullptr;
    }
    if (status == thread_future_status::closed) {
        freeval(payload);
        if (!error.empty())
            yyerror("%s", error.c_str());
        return nullptr;
    }
    return payload;
}

struct value_t *future_try_wait(struct future_state &future) {
    if (future.canceled->load()) {
        struct value_t *result = (struct value_t *)newdictval();
        dict_append_item((struct dict_value_t *)result, newstrval("ok"),
                         newboolval(false));
        dict_append_item((struct dict_value_t *)result, newstrval("closed"),
                         newboolval(true));
        dict_append_item((struct dict_value_t *)result, newstrval("canceled"),
                         newboolval(true));
        return result;
    }
    struct value_t *raw = channel_try_recv_value(future.reply->in());
    if (!raw || raw->type != T_dict)
        return raw;
    struct dict_value_t *dict = (struct dict_value_t *)raw;
    int value_index = -1;
    for (size_t i = 0; i < dict->payload->items.size(); ++i) {
        struct value_t *key = dict->payload->items[i].first;
        if (key->type == T_string &&
            std::strcmp(((struct string_value_t *)key)->value, "value") == 0) {
            value_index = (int)i;
            break;
        }
    }
    if (value_index < 0)
        return raw;
    struct value_t *message = dict->payload->items[(size_t)value_index].second;
    std::shared_ptr<message_state> state;
    if (!get_message_state(message, state))
        return raw;
    struct value_t *payload = nullptr;
    std::string decode_error;
    if (!decode_message_payload(state, payload, decode_error)) {
        yyerror("thread future reply payload: %s", decode_error.c_str());
        freeval(raw);
        return nullptr;
    }
    freeval(dict->payload->items[(size_t)value_index].second);
    dict->payload->items[(size_t)value_index].second = payload;
    return raw;
}

std::string pool_describe(const void *) {
    return "<thread_pool>";
}

struct value_t *pool_stats_value(pool_state &pool) {
    struct value_t *stats = (struct value_t *)newdictval();
    struct dict_value_t *dict = (struct dict_value_t *)stats;
    std::lock_guard<std::mutex> lock(pool.mutex);
    long long alive = 0;
    long long dead = 0;
    long long restarts = 0;
    for (const auto &worker : pool.workers) {
        if (worker->status == worker_status::alive)
            ++alive;
        else if (worker->status == worker_status::dead)
            ++dead;
        restarts += worker->restarts;
    }
    dict_append_item(dict, newstrval("size"),
                     newintval((long long)pool.size));
    dict_append_item(dict, newstrval("workers"),
                     newintval((long long)pool.size));
    dict_append_item(dict, newstrval("ready"),
                     newintval((long long)pool.ready));
    dict_append_item(dict, newstrval("alive"), newintval(alive));
    dict_append_item(dict, newstrval("dead"), newintval(dead));
    dict_append_item(dict, newstrval("restarts"), newintval(restarts));
    dict_append_item(dict, newstrval("restart_limit"),
                     newintval(pool.restart_limit));
    dict_append_item(dict, newstrval("submitted"),
                     newintval(pool.submitted));
    dict_append_item(dict, newstrval("completed"),
                     newintval(pool.completed));
    dict_append_item(dict, newstrval("failed"),
                     newintval(pool.failed));
    dict_append_item(dict, newstrval("active"),
                     newintval(pool.active));
    long long queued = 0;
    if (pool.jobs) {
        std::lock_guard<std::mutex> jobs_lock(pool.jobs->mutex);
        queued = (long long)pool.jobs->queue.size();
    }
    dict_append_item(dict, newstrval("queued"), newintval(queued));
    return stats;
}

std::string future_describe(const void *) {
    return "<thread_future>";
}

struct value_t *pool_get_field(void *data, const char *name) {
    pool_state *raw = static_cast<pool_state *>(data);
    if (!raw || !name) {
        yyerror("thread.pool has no such field");
        return nullptr;
    }
    std::shared_ptr<pool_state> pool = raw->shared_from_this();

    if (std::strcmp(name, "submit") == 0) {
        return newnativeval(
            [pool](const std::vector<struct value_t *> &args) {
                if (args.empty() || args.size() > 2) {
                    yyerror("pool.submit expects value and optional timeout");
                    return (struct value_t *)nullptr;
                }
                long long timeout_ms = 0;
                if (args.size() == 2) {
                    if (args[1]->type != T_int ||
                        ((int_value_t *)args[1])->value < 0) {
                        yyerror("pool.submit timeout must be a "
                                "non-negative integer");
                        return (struct value_t *)nullptr;
                    }
                    timeout_ms = ((int_value_t *)args[1])->value;
                }
                return pool_submit(*pool, args[0], timeout_ms);
            },
            pool);
    }
    if (std::strcmp(name, "close") == 0) {
        return newnativeval(
            [pool](const std::vector<struct value_t *> &) {
                {
                    std::lock_guard<std::mutex> lock(pool->mutex);
                    pool->closing = true;
                }
                channel_close_state(pool->jobs);
                return newnull();
            },
            pool);
    }
    if (std::strcmp(name, "join") == 0) {
        return newnativeval(
            [pool](const std::vector<struct value_t *> &) {
                {
                    std::lock_guard<std::mutex> lock(pool->mutex);
                    if (pool->joined)
                        return newnull();
                    pool->joined = true;
                    pool->closing = true;
                }
                channel_close_state(pool->jobs);
                {
                    parser_lock_suspend parse_suspend;
                    pool->join_workers();
                }
                return newnull();
            },
            pool);
    }
    if (std::strcmp(name, "stats") == 0) {
        return newnativeval(
            [pool](const std::vector<struct value_t *> &) {
                return pool_stats_value(*pool);
            },
            pool);
    }
    if (std::strcmp(name, "size") == 0)
        return newintval((long long)pool->size);

    yyerror("thread.pool has no field %s", name);
    return nullptr;
}

struct value_t *future_get_field(void *data, const char *name) {
    future_state *raw = static_cast<future_state *>(data);
    if (!raw || !name) {
        yyerror("thread.future has no such field");
        return nullptr;
    }
    std::shared_ptr<future_state> future = raw->shared_from_this();

    if (std::strcmp(name, "wait") == 0) {
        return newnativeval(
            [future](const std::vector<struct value_t *> &args) {
                long long timeout_ms = 0;
                if (args.size() > 1) {
                    yyerror("future.wait expects 0 or 1 argument");
                    return (struct value_t *)nullptr;
                }
                if (args.size() == 1) {
                    if (args[0]->type != T_int ||
                        ((int_value_t *)args[0])->value < 0) {
                        yyerror("future.wait timeout must be a "
                                "non-negative integer");
                        return (struct value_t *)nullptr;
                    }
                    timeout_ms = ((int_value_t *)args[0])->value;
                }
                return future_wait(*future, timeout_ms);
            },
            future);
    }
    if (std::strcmp(name, "try_wait") == 0) {
        return newnativeval(
            [future](const std::vector<struct value_t *> &args) {
                if (!args.empty()) {
                    yyerror("future.try_wait expects no arguments");
                    return (struct value_t *)nullptr;
                }
                return future_try_wait(*future);
            },
            future);
    }
    if (std::strcmp(name, "cancel") == 0) {
        return newnativeval(
            [future](const std::vector<struct value_t *> &args) {
                if (!args.empty()) {
                    yyerror("future.cancel expects no arguments");
                    return (struct value_t *)nullptr;
                }
                bool first = !future->canceled->exchange(true);
                if (first)
                    channel_close_state(future->reply->in());
                return newboolval(first);
            },
            future);
    }

    yyerror("thread.future has no field %s", name);
    return nullptr;
}

const struct native_type kPoolType = {
    "thread_pool",
    pool_describe,
    nullptr,
    pool_get_field,
    nullptr,
    nullptr,
};

const struct native_type kFutureType = {
    "thread_future",
    future_describe,
    nullptr,
    future_get_field,
    nullptr,
    nullptr,
    nullptr, nullptr, nullptr, nullptr,
    &kJobCapability,
};

std::shared_ptr<pool_state> create_pool_state(
    std::size_t size, const std::string &script, const std::string &entry,
    long long queue_capacity, long long restart_limit, bool worker_vm,
    std::string &error) {
    std::shared_ptr<pool_state> pool = std::make_shared<pool_state>();
    pool->size = size;
    pool->script = script;
    pool->entry = entry;
    pool->restart_limit = restart_limit;
    pool->worker_vm = worker_vm;
    pool->jobs = make_channel_state(queue_capacity);
    pool->workers.reserve(size);
    for (std::size_t i = 0; i < size; ++i)
        pool->workers.push_back(std::make_unique<pool_worker_slot>());

    auto fail = [&pool, &error](const std::string &message) {
        error = message;
        {
            std::lock_guard<std::mutex> guard(pool->mutex);
            pool->closing = true;
        }
        channel_close_state(pool->jobs);
        pool->join_workers();
    };

    try {
        for (std::size_t i = 0; i < pool->workers.size(); ++i)
            spawn_worker_thread(pool.get(), i);
    } catch (const std::exception &) {
        fail("could not start workers");
        return nullptr;
    }

    std::unique_lock<std::mutex> lock(pool->mutex);
    {
        parser_lock_suspend parse_suspend;
        pool->cv.wait(lock, [&pool] {
            return pool->ready >= pool->size || !pool->startup_error.empty();
        });
    }
    if (!pool->startup_error.empty()) {
        std::string startup_error = pool->startup_error;
        lock.unlock();
        fail(startup_error);
        return nullptr;
    }
    if (pool->all_workers_dead_locked()) {
        lock.unlock();
        fail("all workers failed to start");
        return nullptr;
    }
    lock.unlock();
    return pool;
}

struct value_t *thread_pool(const std::vector<struct value_t *> &args) {
    std::size_t base = 0;
    long long size = 0;
    if (!args.empty() && args[0]->type == T_string) {
        /* Omitted size: size the pool from the process CPU budget. */
        size = (long long)platform_cpu_budget();
    } else if (args.size() >= 2 && args[0]->type == T_int &&
               ((int_value_t *)args[0])->value > 0) {
        size = ((int_value_t *)args[0])->value;
        base = 1;
    } else {
        yyerror("std.thread.pool expects script[, options] or size, script "
                "and optional options");
        return nullptr;
    }
    if (base >= args.size() || args[base]->type != T_string ||
        args.size() > base + 2) {
        yyerror("std.thread.pool expects script[, options] or size, script "
                "and optional options");
        return nullptr;
    }
    std::string script = ((string_value_t *)args[base])->value;
    std::string entry = "handle";
    long long queue_capacity = 1024;
    long long restart_limit = 0;
    bool worker_vm = false;

    if (args.size() == base + 2) {
        struct value_t *options = args[base + 1];
        if (options->type != T_dict) {
            yyerror("std.thread.pool options must be a dict");
            return nullptr;
        }
        struct value_t *entry_value = dict_get_handle(options, "entry");
        if (entry_value) {
            if (entry_value->type != T_string) {
                yyerror("std.thread.pool entry must be a string");
                return nullptr;
            }
            entry = ((string_value_t *)entry_value)->value;
        }
        struct value_t *queue = dict_get_handle(options, "queue");
        if (queue) {
            if (queue->type == T_int &&
                ((int_value_t *)queue)->value > 0) {
                queue_capacity = ((int_value_t *)queue)->value;
            } else if (queue->type == T_string &&
                       std::strcmp(((string_value_t *)queue)->value,
                                   "unbounded") == 0) {
                queue_capacity = -1;
            } else {
                yyerror("std.thread.pool queue must be positive or "
                        "\"unbounded\"");
                return nullptr;
            }
        }
        struct value_t *restart = dict_get_handle(options, "restart_limit");
        if (restart) {
            if (restart->type != T_int ||
                ((int_value_t *)restart)->value < 0) {
                yyerror("std.thread.pool restart_limit must be a "
                        "non-negative integer");
                return nullptr;
            }
            restart_limit = ((int_value_t *)restart)->value;
        }
        struct value_t *vm = dict_get_handle(options, "worker_vm");
        if (vm) {
            if (vm->type != T_bool) {
                yyerror("std.thread.pool worker_vm must be a bool");
                return nullptr;
            }
            worker_vm = ((bool_value_t *)vm)->value;
        }
    }

    std::string error;
    std::shared_ptr<pool_state> pool =
        create_pool_state((std::size_t)size, script, entry, queue_capacity,
                          restart_limit, worker_vm, error);
    if (!pool) {
        yyerror("std.thread.pool: %s", error.c_str());
        return nullptr;
    }
    return new_pool_value(std::move(pool));
}

} // namespace thread_internal
} // namespace ski

using namespace ski::thread_internal;

struct thread_pool_link {
    std::shared_ptr<pool_state> pool;
};

struct thread_future_link {
    std::shared_ptr<future_state> future;
};

std::shared_ptr<thread_pool_link> thread_pool_link_create(
    std::size_t workers, const std::string &script, const std::string &entry,
    long long queue_capacity, long long restart_limit, bool worker_vm,
    std::string &error) {
    std::shared_ptr<pool_state> pool = create_pool_state(
        workers, script, entry, queue_capacity, restart_limit, worker_vm,
        error);
    if (!pool)
        return nullptr;
    std::shared_ptr<thread_pool_link> link =
        std::make_shared<thread_pool_link>();
    link->pool = std::move(pool);
    return link;
}

bool thread_pool_link_submit(
    const std::shared_ptr<thread_pool_link> &pool, struct value_t *payload,
    long long timeout_ms, std::shared_ptr<thread_future_link> &future,
    std::string &error) {
    if (!pool || !pool->pool) {
        error = "thread.pool_failed: pool is not available";
        return false;
    }
    std::shared_ptr<future_state> state;
    if (!pool_submit_raw(*pool->pool, payload, timeout_ms, state, error))
        return false;
    future = std::make_shared<thread_future_link>();
    future->future = std::move(state);
    return true;
}

thread_future_status thread_future_link_wait(
    const std::shared_ptr<thread_future_link> &future, long long timeout_ms,
    struct value_t *&payload, std::string &error) {
    payload = nullptr;
    if (!future || !future->future) {
        error = "thread.pool_failed: future is not available";
        return thread_future_status::closed;
    }
    return future_wait_raw(*future->future, timeout_ms, payload, error);
}

void thread_future_link_cancel(
    const std::shared_ptr<thread_future_link> &future) {
    if (!future || !future->future)
        return;
    bool first = !future->future->canceled->exchange(true);
    if (first)
        channel_close_state(future->future->reply->in());
}

void thread_pool_link_close(const std::shared_ptr<thread_pool_link> &pool) {
    if (!pool || !pool->pool)
        return;
    {
        std::lock_guard<std::mutex> lock(pool->pool->mutex);
        pool->pool->closing = true;
    }
    channel_close_state(pool->pool->jobs);
}

void thread_pool_link_join(const std::shared_ptr<thread_pool_link> &pool) {
    if (!pool || !pool->pool)
        return;
    {
        std::lock_guard<std::mutex> lock(pool->pool->mutex);
        pool->pool->closing = true;
        pool->pool->joined = true;
    }
    channel_close_state(pool->pool->jobs);
    {
        parser_lock_suspend parse_suspend;
        pool->pool->join_workers();
    }
}

struct value_t *thread_pool_link_stats(
    const std::shared_ptr<thread_pool_link> &pool) {
    if (!pool || !pool->pool) {
        yyerror("thread.pool_failed: pool is not available");
        return nullptr;
    }
    return pool_stats_value(*pool->pool);
}

