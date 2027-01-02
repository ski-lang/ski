#include "process_io.h"
#include "builtins_support.h"
#include "io_options.h"

#include "ast.h"
#include "builtin_ids.h"
#include "builtins_io.h"
#include "dict.h"
#include "fiber.h"
#include "process_spawn.h"
#include "task.h"
#include "valuetype.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {

value_t *call_io(int functype, std::vector<value_t *> args) {
    return call_io_builtin(functype, args);
}

using ski::builtins_internal::dict_get;

value_t *wait_async_task(value_t *task, long long timeout_ms,
                         std::string &error,
                         const char *timeout_message) {
    if (!task) {
        error = "cannot start process pipe operation";
        return nullptr;
    }
    if (fiber_in_fiber()) {
        task_ptr pending_task;
        if (!get_task_value(task, pending_task)) {
            freeval(task);
            error = "invalid process pipe task";
            return nullptr;
        }
        auto ready = [pending_task]() {
            return task_get_state(pending_task) != TASK_STATE_PENDING;
        };
        if (!fiber_wait_for(ready, timeout_ms)) {
            value_t *cancelled = call_task_builtin(B_task_cancel, {task});
            if (cancelled)
                freeval(cancelled);
            freeval(task);
            error = timeout_message;
            return nullptr;
        }
    }

    value_t *wait_timeout =
        timeout_ms > 0 ? newintval(timeout_ms) : nullptr;
    std::vector<value_t *> wait_args{task};
    if (wait_timeout)
        wait_args.push_back(wait_timeout);
    value_t *wait_result = call_task_builtin(B_task_try_wait, wait_args);
    if (wait_timeout)
        freeval(wait_timeout);
    if (!wait_result) {
        freeval(task);
        error = "cannot wait for process pipe operation";
        return nullptr;
    }
    result_value_t *result = (result_value_t *)wait_result;
    if (!result->ok) {
        task_ptr pending_task;
        if (get_task_value(task, pending_task) &&
            task_get_state(pending_task) == TASK_STATE_PENDING) {
            value_t *cancelled =
                call_task_builtin(B_task_cancel, {task});
            if (cancelled)
                freeval(cancelled);
        }
        if (result->error && result->error->type == T_error)
            error = ((error_value_t *)result->error)->message;
        else
            error = "process pipe operation failed";
        freeval(wait_result);
        freeval(task);
        return nullptr;
    }
    freeval(task);
    value_t *chunk = result->value;
    result->value = nullptr;
    freeval(wait_result);
    if (!chunk) {
        error = "process pipe operation failed";
        return nullptr;
    }
    return chunk;
}

value_t *read_async_chunk(value_t *stream, long long max_bytes,
                          long long timeout_ms, std::string &error,
                          const char *timeout_message) {
    value_t *size = newintval(max_bytes);
    value_t *options = io_timeout_options(timeout_ms);
    std::vector<value_t *> args{stream, size, options};
    value_t *task = call_io(B_io_read_async, args);
    freeval(size);
    freeval(options);
    if (!task) {
        error = "cannot start process pipe read";
        return nullptr;
    }
    return wait_async_task(task, timeout_ms, error, timeout_message);
}

} // namespace


process_io::process_io(process_io &&other) noexcept
    : stdin_stream(other.stdin_stream),
      stdout_stream(other.stdout_stream),
      pending(std::move(other.pending)),
      read_eof(other.read_eof) {
    other.stdin_stream = nullptr;
    other.stdout_stream = nullptr;
    other.read_eof = false;
}

process_io &process_io::operator=(process_io &&other) noexcept {
    if (this == &other)
        return *this;
    stdin_stream = other.stdin_stream;
    stdout_stream = other.stdout_stream;
    pending = std::move(other.pending);
    read_eof = other.read_eof;
    other.stdin_stream = nullptr;
    other.stdout_stream = nullptr;
    other.read_eof = false;
    return *this;
}

bool process_io::attach(value_t *process, std::string &error) {
    stdin_stream = nullptr;
    stdout_stream = nullptr;
    pending.clear();
    read_eof = false;
    if (!process || process->type != T_dict) {
        error = "process pipe expects a process handle";
        return false;
    }
    dict_value_t *dict = (dict_value_t *)process;
    for (auto &entry : dict->payload->items) {
        if (!entry.first || entry.first->type != T_string)
            continue;
        const char *key = ((string_value_t *)entry.first)->value;
        if (std::strcmp(key, "stdin") == 0)
            stdin_stream = entry.second;
        else if (std::strcmp(key, "stdout") == 0)
            stdout_stream = entry.second;
    }
    if (!stdin_stream || !stdout_stream) {
        stdin_stream = nullptr;
        stdout_stream = nullptr;
        error = "process has no stdio pipes";
        return false;
    }
    return true;
}

bool process_io::usable() const {
    return stdin_stream && stdout_stream;
}

bool process_io::write(const std::string &data) {
    if (!stdin_stream)
        return false;
    std::size_t offset = 0;
    while (offset < data.size()) {
        value_t *bytes = newbytesval(data.substr(offset));
        value_t *task = call_io(B_io_write_async, {stdin_stream, bytes});
        freeval(bytes);
        if (!task)
            return false;
        std::string error;
        value_t *result =
            wait_async_task(task, 0, error, "process pipe write timed out");
        if (!result)
            return false;
        if (result->type != T_int) {
            freeval(result);
            return false;
        }
        const long long written = ((int_value_t *)result)->value;
        freeval(result);
        if (written <= 0 ||
            (std::size_t)written > data.size() - offset)
            return false;
        offset += (std::size_t)written;
    }
    return true;
}

bool process_io::flush() {
    if (!stdin_stream)
        return false;
    value_t *result = call_io(B_io_flush, {stdin_stream});
    if (!result)
        return false;
    freeval(result);
    return true;
}

bool process_io::fill_pending(long long timeout_ms, std::string &error,
                              const char *timeout_message,
                              std::size_t max_bytes) {
    if (!stdout_stream) {
        error = "process pipe has no stdout";
        return false;
    }
    if (read_eof)
        return false;
    const long long request =
        (long long)std::min<std::size_t>(
            max_bytes == 0 ? 65536 : max_bytes, 65536);
    value_t *chunk = read_async_chunk(
        stdout_stream, request, timeout_ms, error, timeout_message);
    if (!chunk)
        return false;
    if (chunk->type == T_null) {
        freeval(chunk);
        read_eof = true;
        return false;
    }
    if (chunk->type != T_bytes) {
        freeval(chunk);
        error = "process pipe expected bytes";
        return false;
    }
    const std::string &bytes = ((bytes_value_t *)chunk)->value;
    if (!bytes.empty())
        pending.append(bytes.data(), bytes.size());
    freeval(chunk);
    return true;
}

value_t *process_io::read_line(long long timeout_ms, std::string &error,
                               std::size_t limit) {
    if (!stdout_stream) {
        error = "process pipe has no stdout";
        return nullptr;
    }
    auto take_buffered_line = [&](std::string &line) -> bool {
        const std::size_t newline = pending.find('\n');
        if (newline == std::string::npos)
            return false;
        line.assign(pending.data(), newline);
        pending.erase(0, newline + 1);
        return true;
    };
    std::string line;
    if (take_buffered_line(line)) {
        if (limit > 0 && line.size() > limit) {
            error = "process pipe line exceeds limit";
            return nullptr;
        }
        return newstrval(line.c_str());
    }
    if (limit > 0 && pending.size() > limit) {
        error = "process pipe line exceeds limit";
        return nullptr;
    }
    if (read_eof) {
        if (pending.empty())
            return nullptr;
        line.swap(pending);
        if (limit > 0 && line.size() > limit) {
            error = "process pipe line exceeds limit";
            return nullptr;
        }
        return newstrval(line.c_str());
    }
    if (timeout_ms <= 0 && !fiber_in_fiber()) {
        std::vector<value_t *> io_args{stdout_stream};
        value_t *options_value = nullptr;
        if (limit > 0) {
            dict_value_t *options = newdictval();
            dict_append_item(options, newstrval("limit"),
                             newintval((long long)limit));
            options_value = (value_t *)options;
            io_args.push_back(options_value);
        }
        value_t *input_line = call_io(B_io_read_line, io_args);
        if (options_value)
            freeval(options_value);
        if (!input_line)
            return nullptr;
        if (input_line->type == T_null) {
            freeval(input_line);
            if (pending.empty())
                return nullptr;
            line.swap(pending);
            if (limit > 0 && line.size() > limit) {
                error = "process pipe line exceeds limit";
                return nullptr;
            }
            return newstrval(line.c_str());
        }
        std::string text;
        if (input_line->type == T_bytes)
            text = ((bytes_value_t *)input_line)->value;
        else if (input_line->type == T_string)
            text = ((string_value_t *)input_line)->value;
        freeval(input_line);
        if (limit > 0 && pending.size() + text.size() > limit) {
            error = "process pipe line exceeds limit";
            return nullptr;
        }
        line = std::move(pending);
        pending.clear();
        line += text;
        return newstrval(line.c_str());
    }

    const auto start = std::chrono::steady_clock::now();
    for (;;) {
        if (take_buffered_line(line)) {
            if (limit > 0 && line.size() > limit) {
                error = "process pipe line exceeds limit";
                return nullptr;
            }
            return newstrval(line.c_str());
        }
        if (limit > 0 && pending.size() > limit) {
            error = "process pipe line exceeds limit";
            return nullptr;
        }
        long long remaining = 0;
        if (timeout_ms > 0) {
            const auto now = std::chrono::steady_clock::now();
            const long long elapsed =
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    now - start)
                    .count();
            remaining = timeout_ms - elapsed;
            if (remaining <= 0) {
                error = "process pipe read timed out";
                return nullptr;
            }
        }
        if (read_eof)
            break;
        if (!fill_pending(remaining, error,
                          "process pipe read timed out", 65536)) {
            if (!error.empty())
                return nullptr;
            break;
        }
    }
    if (!pending.empty()) {
        line.swap(pending);
        if (limit > 0 && line.size() > limit) {
            error = "process pipe line exceeds limit";
            return nullptr;
        }
        return newstrval(line.c_str());
    }
    return nullptr;
}

value_t *process_io::read_exact(std::size_t size, long long timeout_ms,
                                  std::string &error) {
    if (size == 0)
        return newbytesval(std::string());
    const auto start = std::chrono::steady_clock::now();
    while (pending.size() < size) {
        if (read_eof) {
            error = "process closed its stdout";
            return nullptr;
        }
        long long remaining = 0;
        if (timeout_ms > 0) {
            const auto now = std::chrono::steady_clock::now();
            const long long elapsed =
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    now - start)
                    .count();
            remaining = timeout_ms - elapsed;
            if (remaining <= 0) {
                error = "process pipe body read timed out";
                return nullptr;
            }
        }
        const std::size_t request =
            std::min<std::size_t>(size - pending.size(), 65536);
        const std::size_t before = pending.size();
        if (!fill_pending(remaining, error,
                          "process pipe body read timed out", request)) {
            if (error.empty()) {
                error = "process closed its stdout";
            }
            return nullptr;
        }
        if (pending.size() == before) {
            error = "process pipe body read failed";
            return nullptr;
        }
    }
    std::string buffered(pending.data(), size);
    pending.erase(0, size);
    return newbytesval(std::move(buffered));
}

void process_io::close_streams() {
    if (stdin_stream) {
        value_t *result = call_io(B_io_close, {stdin_stream});
        if (result)
            freeval(result);
        stdin_stream = nullptr;
    }
    stdout_stream = nullptr;
    pending.clear();
    read_eof = false;
}

// ---------------------------------------------------------------------------
// Public std.process.spawn_pipe / std.process.io value
// ---------------------------------------------------------------------------

struct process_io_value : std::enable_shared_from_this<process_io_value> {
    value_t *process = nullptr;
    process_io io;

    ~process_io_value() { close(); }

    void close() {
        io.close_streams();
        /* process_io only borrows the process dict to keep its stdio streams
         * alive.  Lifecycle control belongs to the process handle, never to
         * this adapter. */
        if (process) {
            freeval(process);
            process = nullptr;
        }
    }
};

std::string process_io_describe(const void *data) {
    const process_io_value *state =
        static_cast<const process_io_value *>(data);
    return state && state->process ? "<process_io>"
                                   : "<process_io: closed>";
}

value_t *io_method(value_t *self,
                   const std::shared_ptr<process_io_value> &state,
                   const char *name) {
    auto method = [state, self](
        std::function<value_t *(const std::vector<value_t *> &)> call) {
        value_t *fn = newnativeval(std::move(call), state);
        native_add_child(fn, self);
        return fn;
    };
    if (std::strcmp(name, "write") == 0) {
        return method([state](const std::vector<value_t *> &args) {
            if (args.size() != 1) {
                yyerror("process_io.write expects 1 argument");
                return (value_t *)nullptr;
            }
            std::string data;
            if (args[0]->type == T_bytes)
                data = ((bytes_value_t *)args[0])->value;
            else if (args[0]->type == T_string)
                data = ((string_value_t *)args[0])->value;
            else {
                yyerror("process_io.write expects bytes or string");
                return (value_t *)nullptr;
            }
            if (!state->io.write(data)) {
                yyerror("process_io.write failed");
                return (value_t *)nullptr;
            }
            return newintval((long long)data.size());
        });
    }
    if (std::strcmp(name, "flush") == 0) {
        return method([state](const std::vector<value_t *> &args) {
            if (!args.empty()) {
                yyerror("process_io.flush expects no arguments");
                return (value_t *)nullptr;
            }
            if (!state->io.flush()) {
                yyerror("process_io.flush failed");
                return (value_t *)nullptr;
            }
            return newnull();
        });
    }
    if (std::strcmp(name, "read_line") == 0) {
        return method([state](const std::vector<value_t *> &args) {
            long long timeout = 0;
            std::size_t limit = 0;
            if (args.size() == 1 && args[0]->type == T_dict) {
                value_t *timeout_value = dict_get(args[0], "timeout_ms");
                if (timeout_value) {
                    if (timeout_value->type != T_int ||
                        ((int_value_t *)timeout_value)->value < 0) {
                        yyerror("process_io.read_line timeout_ms must be "
                                "a non-negative integer");
                        return (value_t *)nullptr;
                    }
                    timeout = ((int_value_t *)timeout_value)->value;
                }
                value_t *limit_value = dict_get(args[0], "limit");
                if (limit_value) {
                    if (limit_value->type != T_int ||
                        ((int_value_t *)limit_value)->value < 0) {
                        yyerror("process_io.read_line limit must be a "
                                "non-negative integer");
                        return (value_t *)nullptr;
                    }
                    limit = (std::size_t)((int_value_t *)limit_value)->value;
                }
            } else {
                if (args.size() > 2) {
                    yyerror("process_io.read_line expects timeout or "
                            "options");
                    return (value_t *)nullptr;
                }
                if (!args.empty()) {
                    if (args[0]->type != T_int ||
                        ((int_value_t *)args[0])->value < 0) {
                        yyerror("process_io.read_line timeout must be "
                                "non-negative");
                        return (value_t *)nullptr;
                    }
                    timeout = ((int_value_t *)args[0])->value;
                }
                if (args.size() == 2) {
                    if (args[1]->type != T_int ||
                        ((int_value_t *)args[1])->value < 0) {
                        yyerror("process_io.read_line limit must be a "
                                "non-negative integer");
                        return (value_t *)nullptr;
                    }
                    limit = (std::size_t)((int_value_t *)args[1])->value;
                }
            }
            std::string error;
            value_t *line = state->io.read_line(timeout, error, limit);
            if (!line) {
                if (!error.empty())
                    yyerror("%s", error.c_str());
                return (value_t *)nullptr;
            }
            return line;
        });
    }
    if (std::strcmp(name, "read_exact") == 0) {
        return method([state](const std::vector<value_t *> &args) {
            if (args.empty() || args.size() > 2 ||
                args[0]->type != T_int ||
                ((int_value_t *)args[0])->value < 0) {
                yyerror("process_io.read_exact expects size[, timeout_ms]");
                return (value_t *)nullptr;
            }
            long long timeout = 0;
            if (args.size() == 2) {
                if (args[1]->type != T_int ||
                    ((int_value_t *)args[1])->value < 0) {
                    yyerror("process_io.read_exact timeout must be non-negative");
                    return (value_t *)nullptr;
                }
                timeout = ((int_value_t *)args[1])->value;
            }
            std::string error;
            value_t *data = state->io.read_exact(
                (std::size_t)((int_value_t *)args[0])->value, timeout, error);
            if (!data) {
                if (!error.empty())
                    yyerror("%s", error.c_str());
                return (value_t *)nullptr;
            }
            return data;
        });
    }
    if (std::strcmp(name, "close") == 0) {
        return method([state](const std::vector<value_t *> &args) {
            if (!args.empty()) {
                yyerror("process_io.close expects no arguments");
                return (value_t *)nullptr;
            }
            state->close();
            return newnull();
        });
    }
    yyerror("process_io has no field %s", name);
    return (value_t *)nullptr;
}

value_t *process_io_get_field(value_t *self, void *data, const char *name) {
    process_io_value *raw = static_cast<process_io_value *>(data);
    if (!raw || !name) {
        yyerror("process_io has no field");
        return (value_t *)nullptr;
    }
    return io_method(self, raw->shared_from_this(), name);
}

void process_io_for_each_child(
    const void *data,
    const std::function<void(const struct value_t *child)> &visit) {
    const process_io_value *state =
        static_cast<const process_io_value *>(data);
    if (!state)
        return;
    if (state->process)
        visit(state->process);
    if (state->io.stdin_stream)
        visit(state->io.stdin_stream);
    if (state->io.stdout_stream)
        visit(state->io.stdout_stream);
}

/* Compatibility entry point for callers that only hold the payload. */
value_t *process_io_get_field_plain(void *data, const char *name) {
    return process_io_get_field(nullptr, data, name);
}

bool process_io_ready(void *data, bool &readable, bool &writable,
                      bool &closed, std::string &error) {
    readable = false;
    writable = false;
    closed = false;
    error.clear();
    process_io_value *raw = static_cast<process_io_value *>(data);
    if (!raw || !raw->io.stdout_stream) {
        closed = true;
        return true;
    }
    if (!raw->io.pending.empty())
        readable = true;
    if (raw->io.read_eof) {
        closed = true;
        return true;
    }
    userdata_value_t *output =
        (userdata_value_t *)raw->io.stdout_stream;
    if (!output || !output->meta || !output->meta->stream ||
        !output->meta->stream->ready) {
        error = "process pipe does not support readiness";
        return false;
    }
    bool out_r = false, out_w = false, out_c = false;
    std::string output_error;
    if (!output->meta->stream->ready(
            output->data.get(), out_r, out_w, out_c, output_error)) {
        if (!readable) {
            error = output_error;
            return false;
        }
        return true;
    }
    readable = readable || out_r;
    closed = out_c;
    return true;
}

const native_type kProcessIoType = {
    "process_io",
    process_io_describe,
    nullptr,
    process_io_get_field_plain,
    nullptr,
    process_io_for_each_child,
    process_io_get_field,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    &process_io_ready,
};

static std::shared_ptr<process_io_value> get_process_io_arg(
    value_t *value, const char *who) {
    if (!value || value->type != T_userdata) {
        yyerror("%s expects a process_io, got %s", who, typename_of(value));
        return nullptr;
    }
    userdata_value_t *userdata = (userdata_value_t *)value;
    if (userdata->meta != &kProcessIoType || !userdata->data) {
        yyerror("%s expects a process_io, got %s", who, typename_of(value));
        return nullptr;
    }
    return std::static_pointer_cast<process_io_value>(userdata->data);
}

static value_t *process_io_fill_builtin(const std::vector<value_t *> &args) {
    if (args.size() < 2 || args.size() > 3 ||
        args[1]->type != T_int ||
        ((int_value_t *)args[1])->value < 0) {
        yyerror("std._process_io.fill expects io, timeout_ms[, message]");
        return nullptr;
    }
    auto state = get_process_io_arg(args[0], "std._process_io.fill");
    if (!state)
        return nullptr;
    const char *message = "process pipe read timed out";
    if (args.size() == 3) {
        if (args[2]->type != T_string) {
            yyerror("std._process_io.fill message must be a string");
            return nullptr;
        }
        message = ((string_value_t *)args[2])->value;
    }
    std::string error;
    const long long timeout = ((int_value_t *)args[1])->value;
    if (!state->io.fill_pending(timeout, error, message)) {
        if (!error.empty()) {
            yyerror("%s", error.c_str());
            return nullptr;
        }
        return newboolval(false);
    }
    return newboolval(true);
}

static value_t *process_io_peek_line_builtin(
    const std::vector<value_t *> &args) {
    if (args.size() < 1 || args.size() > 2 ||
        (args.size() == 2 &&
         (args[1]->type != T_int ||
          ((int_value_t *)args[1])->value < 0))) {
        yyerror("std._process_io.peek_line expects io[, limit]");
        return nullptr;
    }
    auto state = get_process_io_arg(args[0], "std._process_io.peek_line");
    if (!state)
        return nullptr;
    const std::size_t limit =
        args.size() == 2
            ? (std::size_t)((int_value_t *)args[1])->value
            : 0;
    if (!state->io.stdout_stream) {
        yyerror("process pipe has no stdout");
        return nullptr;
    }
    std::string &pending = state->io.pending;
    const std::size_t newline = pending.find('\n');
    if (newline != std::string::npos) {
        if (limit > 0 && newline > limit) {
            yyerror("process pipe line exceeds limit");
            return nullptr;
        }
        return newstrval(pending.substr(0, newline).c_str());
    }
    if (limit > 0 && pending.size() > limit) {
        yyerror("process pipe line exceeds limit");
        return nullptr;
    }
    if (state->io.read_eof) {
        if (pending.empty())
            return newnull();
        return newstrval(pending.c_str());
    }
    return newnull();
}

static value_t *process_io_peek_exact_builtin(
    const std::vector<value_t *> &args) {
    if (args.size() != 2 || args[1]->type != T_int ||
        ((int_value_t *)args[1])->value < 0) {
        yyerror("std._process_io.peek_exact expects io, size");
        return nullptr;
    }
    auto state = get_process_io_arg(args[0], "std._process_io.peek_exact");
    if (!state)
        return nullptr;
    const std::size_t size =
        (std::size_t)((int_value_t *)args[1])->value;
    if (state->io.pending.size() < size)
        return newnull();
    return newbytesval(state->io.pending.substr(0, size));
}

static value_t *process_io_consume_builtin(
    const std::vector<value_t *> &args) {
    if (args.size() != 2 || args[1]->type != T_int ||
        ((int_value_t *)args[1])->value < 0) {
        yyerror("std._process_io.consume expects io, size");
        return nullptr;
    }
    auto state = get_process_io_arg(args[0], "std._process_io.consume");
    if (!state)
        return nullptr;
    const std::size_t size =
        (std::size_t)((int_value_t *)args[1])->value;
    if (size > state->io.pending.size()) {
        yyerror("process pipe consume exceeds buffered bytes");
        return nullptr;
    }
    state->io.pending.erase(0, size);
    return newnull();
}

static value_t *process_io_consume_line_builtin(
    const std::vector<value_t *> &args) {
    if (args.size() != 1) {
        yyerror("std._process_io.consume_line expects io");
        return nullptr;
    }
    auto state = get_process_io_arg(args[0],
                                    "std._process_io.consume_line");
    if (!state)
        return nullptr;
    std::string &pending = state->io.pending;
    const std::size_t newline = pending.find('\n');
    const std::size_t size =
        newline == std::string::npos ? pending.size() : newline + 1;
    pending.erase(0, size);
    return newnull();
}

static value_t *process_io_pending_size_builtin(
    const std::vector<value_t *> &args) {
    if (args.size() != 1) {
        yyerror("std._process_io.pending_size expects io");
        return nullptr;
    }
    auto state = get_process_io_arg(args[0],
                                    "std._process_io.pending_size");
    if (!state)
        return nullptr;
    return newintval((long long)state->io.pending.size());
}

value_t *new_process_io_value(std::shared_ptr<process_io_value> state) {
    return newuserdataval(&kProcessIoType, std::move(state));
}

value_t *call_process_io_builtin(
    int functype, const std::vector<struct value_t *> &args) {
    if (functype == B_process_spawn_pipe) {
        if (args.empty() || args.size() > 2 ||
            args[0]->type != T_string) {
            yyerror("std.process.spawn_pipe expects command[, options]");
            return nullptr;
        }
        std::vector<value_t *> spawn_args{dupval(args[0])};
        if (args.size() == 2)
            spawn_args.push_back(dupval(args[1]));
        value_t *process = call_process_spawn_builtin(
            B_process_spawn_command, spawn_args);
        for (value_t *arg : spawn_args)
            freeval(arg);
        if (!process)
            return nullptr;
        auto state = std::make_shared<process_io_value>();
        state->process = process;
        std::string error;
        if (!state->io.attach(process, error)) {
            yyerror("%s", error.c_str());
            state->close();
            return nullptr;
        }
        dict_value_t *result = newdictval();
        dict_append_item(result, newstrval("process"), dupval(process));
        dict_append_item(result, newstrval("io"),
                         new_process_io_value(std::move(state)));
        return (value_t *)result;
    }
    if (functype == B_process_io) {
        if (args.size() != 1) {
            yyerror("std.process.io expects 1 argument");
            return nullptr;
        }
        auto state = std::make_shared<process_io_value>();
        state->process = dupval(args[0]);
        std::string error;
        if (!state->io.attach(state->process, error)) {
            yyerror("%s", error.c_str());
            return nullptr;
        }
        return new_process_io_value(std::move(state));
    }
    if (functype == B_process_io_fill)
        return process_io_fill_builtin(args);
    if (functype == B_process_io_peek_line)
        return process_io_peek_line_builtin(args);
    if (functype == B_process_io_peek_exact)
        return process_io_peek_exact_builtin(args);
    if (functype == B_process_io_consume)
        return process_io_consume_builtin(args);
    if (functype == B_process_io_consume_line)
        return process_io_consume_line_builtin(args);
    if (functype == B_process_io_pending_size)
        return process_io_pending_size_builtin(args);
    yyerror("unknown process_io builtin");
    return nullptr;
}
