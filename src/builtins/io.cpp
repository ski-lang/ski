#include "builtins_io.h"
#include "builtins_support.h"

#include "ast.h"
#include "async_support.h"
#include "builtin_enum.h"
#include "dict.h"
#include "encoding.h"
#include "eval.h"
#include "event_loop.h"
#include "fiber.h"
#include "platform.h"
#include "repl.h"
#include "stdio_stream.h"
#include "task.h"
#include "valuetype.h"

#include <uv.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#ifndef _WIN32
#include <cerrno>
#include <poll.h>
#endif
#include <thread>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#include "control_runtime.h"

namespace {

struct stream_view {
    const stream_ops *ops = NULL;
    void *data = NULL;
    std::shared_ptr<void> owner;
};

bool get_stream(value_t *value, stream_view &view, const char *who) {
    if (!value || value->type != T_userdata) {
        yyerror("%s expects a stream, got %s", who, typename_of(value));
        return false;
    }
    userdata_value_t *userdata = (userdata_value_t *)value;
    if (!userdata->meta || !userdata->meta->stream || !userdata->data) {
        yyerror("%s expects a stream, got %s", who, typename_of(value));
        return false;
    }
    view.ops = userdata->meta->stream;
    view.data = userdata->data.get();
    view.owner = userdata->data;
    return true;
}

using ski::builtins_internal::dict_get;

bool io_stream_fd_ready(std::intptr_t fd, bool &readable, bool &writable,
                        bool &closed, std::string &error) {
    readable = false;
    writable = false;
    closed = false;
    error.clear();
#ifdef _WIN32
    (void)fd;
    error = "stream readiness is not supported on this platform";
    return false;
#else
    struct pollfd item{};
    item.fd = static_cast<int>(fd);
    item.events = POLLIN | POLLOUT;
    int rc = 0;
    do {
        rc = ::poll(&item, 1, 0);
    } while (rc < 0 && errno == EINTR);
    if (rc < 0) {
        error = std::strerror(errno);
        return false;
    }
    if (rc == 0)
        return true;
    readable = (item.revents & POLLIN) != 0;
    writable = (item.revents & POLLOUT) != 0;
    closed = (item.revents & (POLLHUP | POLLERR | POLLNVAL)) != 0;
    return true;
#endif
}

struct ready_source {
    io_ready_fn ready = nullptr;
    void *data = nullptr;
    std::shared_ptr<void> owner;
};

bool get_ready_source(value_t *value, ready_source &out, const char *who) {
    out = ready_source{};
    if (!value || value->type != T_userdata) {
        yyerror("%s expects a stream, got %s", who, typename_of(value));
        return false;
    }
    userdata_value_t *userdata = (userdata_value_t *)value;
    if (!userdata->meta || !userdata->data) {
        yyerror("%s expects a stream, got %s", who, typename_of(value));
        return false;
    }
    if (userdata->meta->stream && userdata->meta->stream->ready) {
        out.ready = userdata->meta->stream->ready;
    } else if (userdata->meta->ready) {
        out.ready = userdata->meta->ready;
    } else {
        yyerror("%s: stream does not support readiness", who);
        return false;
    }
    out.data = userdata->data.get();
    out.owner = userdata->data;
    return true;
}

bool select_wait_slice() {
    if (fiber_in_fiber()) {
        if (!fiber_wait_for([]() { return false; }, 1)) {
            if (!runtime_interrupted())
                yyerror("task was cancelled");
            return false;
        }
        return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    return true;
}

value_t *io_select(const std::vector<value_t *> &args) {
    if (args.size() < 1 || args.size() > 2) {
        yyerror("std.io.select expects a list of streams and optional timeout");
        return NULL;
    }
    if (args[0]->type != T_list) {
        yyerror("std.io.select expects a list of streams");
        return NULL;
    }
    long long timeout_ms = 0;
    if (args.size() == 2) {
        if (args[1]->type != T_int ||
            ((int_value_t *)args[1])->value < 0) {
            yyerror("std.io.select timeout must be a non-negative integer");
            return NULL;
        }
        timeout_ms = ((int_value_t *)args[1])->value;
    }
    list_value_t *values = (list_value_t *)args[0];
    if (!values->payload || values->payload->items.empty()) {
        yyerror("std.io.select expects at least one stream");
        return NULL;
    }
    std::vector<ready_source> sources;
    sources.reserve(values->payload->items.size());
    for (value_t *item : values->payload->items) {
        ready_source source;
        if (!get_ready_source(item, source, "std.io.select"))
            return NULL;
        sources.push_back(std::move(source));
    }
    static SKI_THREAD_LOCAL size_t cursor = 0;
    const size_t start = cursor++ % sources.size();
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(
                              timeout_ms > 0 ? timeout_ms : 0);
    while (true) {
        if (runtime_interrupted())
            return NULL;
        for (size_t k = 0; k < sources.size(); ++k) {
            const size_t i = (start + k) % sources.size();
            bool readable = false;
            bool writable = false;
            bool closed = false;
            std::string error;
            if (!sources[i].ready(sources[i].data, readable, writable,
                                  closed, error)) {
                yyerror("std.io.select: %s",
                        error.empty() ? "readiness check failed"
                                      : error.c_str());
                return NULL;
            }
            if (readable || writable || closed) {
                dict_value_t *result = newdictval();
                dict_append_item(result, newstrval("index"),
                                 newintval((long long)i));
                dict_append_item(result, newstrval("readable"),
                                 newboolval(readable));
                dict_append_item(result, newstrval("writable"),
                                 newboolval(writable));
                dict_append_item(result, newstrval("closed"),
                                 newboolval(closed));
                return (value_t *)result;
            }
        }
        if (timeout_ms > 0 &&
            std::chrono::steady_clock::now() >= deadline) {
            dict_value_t *result = newdictval();
            dict_append_item(result, newstrval("index"), newintval(-1));
            dict_append_item(result, newstrval("timeout"), newboolval(true));
            return (value_t *)result;
        }
        if (!select_wait_slice())
            return NULL;
    }
}

bool get_options_arg(const std::vector<value_t *> &args, std::size_t index,
                     value_t *&options, const char *who) {
    options = NULL;
    if (args.size() <= index)
        return true;
    if (args[index]->type != T_dict) {
        yyerror("%s expects the optional argument to be a dict", who);
        return false;
    }
    options = args[index];
    return true;
}

bool option_int(value_t *options, const char *key, long long fallback,
                long long &out, const char *who) {
    out = fallback;
    if (!options)
        return true;
    value_t *value = dict_get(options, key);
    if (!value)
        return true;
    if (value->type != T_int) {
        yyerror("%s option %s must be an integer", who, key);
        return false;
    }
    out = ((int_value_t *)value)->value;
    return true;
}

bool option_string(value_t *options, const char *key, const std::string &fallback,
                   std::string &out, const char *who) {
    out = fallback;
    if (!options)
        return true;
    value_t *value = dict_get(options, key);
    if (!value)
        return true;
    if (value->type != T_string) {
        yyerror("%s option %s must be a string", who, key);
        return false;
    }
    out = ((string_value_t *)value)->value;
    return true;
}

bool timeout_option(value_t *options, long long &timeout_ms, const char *who) {
    if (!option_int(options, "timeout_ms", 0, timeout_ms, who))
        return false;
    if (timeout_ms < 0) {
        yyerror("%s option timeout_ms must be non-negative", who);
        return false;
    }
    return true;
}

bool size_option(value_t *options, const char *key, std::size_t fallback,
                 bool allow_zero, std::size_t &out, const char *who) {
    long long value = 0;
    if (!option_int(options, key, (long long)fallback, value, who))
        return false;
    if (value < 0 || (!allow_zero && value == 0)) {
        yyerror("%s option %s must be a positive integer", who, key);
        return false;
    }
    out = (std::size_t)value;
    return true;
}

bool whence_option(value_t *options, int &whence, const char *who) {
    whence = 0;
    if (!options || options->type != T_dict)
        return true;
    value_t *value = dict_get(options, "whence");
    if (!value)
        return true;
    std::string name;
    if (!builtin_enum_arg_name(value, "std.io", "SeekWhence", name)) {
        yyerror("%s option whence must be std.io.SeekWhence", who);
        return false;
    }
    if (name == "Set") whence = 0;
    else if (name == "Current") whence = 1;
    else if (name == "End") whence = 2;
    else {
        yyerror("%s option whence must be std.io.SeekWhence", who);
        return false;
    }
    return true;
}

bool errors_option(value_t *options, std::string &errors, const char *who) {
    errors = "strict";
    if (!options || options->type != T_dict)
        return true;
    value_t *value = dict_get(options, "errors");
    if (!value)
        return true;
    std::string name;
    if (!builtin_enum_arg_name(value, "std.encoding", "ErrorMode", name)) {
        yyerror("%s option errors must be std.encoding.ErrorMode", who);
        return false;
    }
    if (name == "Strict") errors = "strict";
    else if (name == "Replace") errors = "replace";
    else if (name == "Ignore") errors = "ignore";
    else {
        yyerror("%s option errors must be std.encoding.ErrorMode", who);
        return false;
    }
    return true;
}

bool get_size(value_t *value, std::size_t &size, bool allow_zero,
              const char *who) {
    if (!value || value->type != T_int ||
        ((int_value_t *)value)->value < 0) {
        yyerror("%s expects a non-negative size", who);
        return false;
    }
    long long requested = ((int_value_t *)value)->value;
    if (!allow_zero && requested == 0) {
        yyerror("%s size must be greater than zero", who);
        return false;
    }
    size = (std::size_t)requested;
    return true;
}

bool get_bytes(value_t *value, std::string &data, const char *who) {
    if (value && value->type == T_bytes) {
        data = ((bytes_value_t *)value)->value;
        return true;
    }
    yyerror("%s data must be bytes, got %s", who, typename_of(value));
    return false;
}

bool get_text(value_t *value, std::string &data, const char *who) {
    if (value && value->type == T_string) {
        data = ((string_value_t *)value)->value;
        return true;
    }
    yyerror("%s text must be a string, got %s", who, typename_of(value));
    return false;
}

const char *io_error_kind(const std::string &error) {
    if (error.find("cannot be closed") != std::string::npos)
        return "io.not_closable";
    if (error.find("async unsupported") != std::string::npos)
        return "io.async_unsupported";
    if (error.find("closed") != std::string::npos)
        return "io.closed";
    if (error.find("timed out") != std::string::npos ||
        error.find("timeout") != std::string::npos)
        return "io.timeout";
    if (error.find("not seekable") != std::string::npos)
        return "io.not_seekable";
    if (error.find("not readable") != std::string::npos)
        return "io.not_readable";
    if (error.find("not writable") != std::string::npos ||
        error.find("not flushable") != std::string::npos)
        return "io.not_writable";
    if (error.find("write returned") != std::string::npos ||
        error.find("short write") != std::string::npos)
        return "io.short_write";
    return "io.error";
}

void raise_io_error(const char *kind, const std::string &message) {
    if (runtime_interrupted())
        return;
    eval_raise(newerrorval(kind, message));
}

void report_stream_error(const char *who, const std::string &error) {
    (void)who;
    if (runtime_interrupted())
        return;
    raise_io_error(io_error_kind(error),
                   error.empty() ? "stream error" : error);
}

bool write_all_data(const stream_view &stream, const std::string &data,
                    long long timeout_ms, std::size_t &written,
                    std::string &error) {
    written = 0;
    while (written < data.size()) {
        std::size_t count = 0;
        if (!stream.ops->write(stream.data, data.substr(written), timeout_ms,
                               count, error))
            return false;
        if (count == 0) {
            error = "write returned 0 bytes";
            return false;
        }
        written += count;
        if (written > data.size()) {
            error = "write returned too many bytes";
            return false;
        }
    }
    return true;
}

struct buffered_stream {
    value_t *source = NULL;
    const stream_ops *source_ops = NULL;
    void *source_data = NULL;
    std::shared_ptr<void> source_owner;
    std::size_t buffer_size = 8192;
    std::string read_buffer;
    std::size_t read_offset = 0;
    bool source_eof = false;
    std::string write_buffer;
    bool closed = false;

    ~buffered_stream() {
        freeval(source);
        source = NULL;
    }
};

std::string describe_buffered(const void *data) {
    (void)data;
    return "<buffered stream>";
}

bool buffered_flush_write(buffered_stream *stream, long long timeout_ms,
                          std::string &error) {
    if (stream->write_buffer.empty())
        return true;
    stream_view source;
    source.ops = stream->source_ops;
    source.data = stream->source_data;
    std::size_t written = 0;
    if (!write_all_data(source, stream->write_buffer, timeout_ms, written,
                        error))
        return false;
    stream->write_buffer.clear();
    return true;
}

value_t *completed_io_task(value_t *value) {
    task_ptr task = task_create();
    task_complete(task, value);
    return new_task_value(std::move(task));
}

bool buffered_read(void *data, std::size_t max_bytes, long long timeout_ms,
                   std::string &out, bool &eof, std::string &error) {
    buffered_stream *stream = static_cast<buffered_stream *>(data);
    out.clear();
    eof = false;
    if (!stream || stream->closed) {
        error = "stream is closed";
        return false;
    }

    if (stream->read_offset < stream->read_buffer.size()) {
        std::size_t available =
            stream->read_buffer.size() - stream->read_offset;
        std::size_t count = std::min(max_bytes, available);
        out.assign(stream->read_buffer, stream->read_offset, count);
        stream->read_offset += count;
        if (stream->read_offset == stream->read_buffer.size()) {
            stream->read_buffer.clear();
            stream->read_offset = 0;
        }
        return true;
    }

    if (stream->source_eof) {
        eof = true;
        return true;
    }

    /* Large reads bypass the buffer; small reads fill it once. */
    if (max_bytes >= stream->buffer_size) {
        bool source_eof = false;
        if (!stream->source_ops->read(stream->source_data, max_bytes,
                                      timeout_ms, out, source_eof, error))
            return false;
        stream->source_eof = source_eof;
        return true;
    }

    std::string chunk;
    bool source_eof = false;
    if (!stream->source_ops->read(stream->source_data, stream->buffer_size,
                                  timeout_ms, chunk, source_eof, error))
        return false;
    stream->source_eof = source_eof;
    if (chunk.empty()) {
        eof = source_eof;
        return true;
    }

    stream->read_buffer = std::move(chunk);
    stream->read_offset = 0;
    std::size_t count =
        std::min(max_bytes, stream->read_buffer.size());
    out.assign(stream->read_buffer, 0, count);
    stream->read_offset = count;
    if (stream->read_offset == stream->read_buffer.size()) {
        stream->read_buffer.clear();
        stream->read_offset = 0;
    }
    return true;
}

bool buffered_write(void *data, const std::string &bytes,
                    long long timeout_ms, std::size_t &written,
                    std::string &error) {
    buffered_stream *stream = static_cast<buffered_stream *>(data);
    written = 0;
    if (!stream || stream->closed) {
        error = "stream is closed";
        return false;
    }
    stream->write_buffer += bytes;
    written = bytes.size();
    if (stream->write_buffer.size() >= stream->buffer_size &&
        !buffered_flush_write(stream, timeout_ms, error))
        return false;
    return true;
}

bool buffered_flush(void *data, std::string &error) {
    buffered_stream *stream = static_cast<buffered_stream *>(data);
    if (!stream || stream->closed) {
        error = "stream is closed";
        return false;
    }
    if (!buffered_flush_write(stream, 0, error))
        return false;
    if (stream->source_ops->flush &&
        !stream->source_ops->flush(stream->source_data, error))
        return false;
    return true;
}

bool buffered_close(void *data, bool &was_open, std::string &error) {
    buffered_stream *stream = static_cast<buffered_stream *>(data);
    if (!stream || stream->closed) {
        was_open = false;
        return true;
    }
    if (!buffered_flush_write(stream, 0, error))
        return false;
    was_open = true;
    if (stream->source_ops->close) {
        bool source_was_open = false;
        if (!stream->source_ops->close(stream->source_data, source_was_open,
                                       error))
            return false;
    }
    stream->closed = true;
    return true;
}

bool buffered_eof(void *data, bool &eof, std::string &error) {
    buffered_stream *stream = static_cast<buffered_stream *>(data);
    if (!stream || stream->closed) {
        error = "stream is closed";
        return false;
    }
    if (stream->read_offset < stream->read_buffer.size()) {
        eof = false;
        return true;
    }
    if (stream->source_eof) {
        eof = true;
        return true;
    }
    if (!stream->source_ops->eof) {
        eof = false;
        return true;
    }
    return stream->source_ops->eof(stream->source_data, eof, error);
}

bool buffered_seekable(void *data) {
    buffered_stream *stream = static_cast<buffered_stream *>(data);
    return stream && !stream->closed && stream->source_ops->seekable &&
           stream->source_ops->seekable(stream->source_data);
}

bool buffered_seek(void *data, long long offset, int whence,
                   long long &position, std::string &error) {
    buffered_stream *stream = static_cast<buffered_stream *>(data);
    if (!stream || stream->closed) {
        error = "stream is closed";
        return false;
    }
    if (!stream->source_ops->seek) {
        error = "stream is not seekable";
        return false;
    }
    if (!buffered_flush_write(stream, 0, error))
        return false;
    stream->read_buffer.clear();
    stream->read_offset = 0;
    stream->source_eof = false;
    return stream->source_ops->seek(stream->source_data, offset, whence,
                                    position, error);
}

bool buffered_tell(void *data, long long &position, std::string &error) {
    buffered_stream *stream = static_cast<buffered_stream *>(data);
    if (!stream || stream->closed) {
        error = "stream is closed";
        return false;
    }
    if (!stream->source_ops->tell) {
        error = "stream is not seekable";
        return false;
    }
    if (!buffered_flush_write(stream, 0, error))
        return false;
    if (!stream->source_ops->tell(stream->source_data, position, error))
        return false;
    if (stream->read_offset < stream->read_buffer.size()) {
        position -= (long long)(stream->read_buffer.size() -
                                stream->read_offset);
    }
    return true;
}

value_t *buffered_read_async(void *data,
                             const std::shared_ptr<void> &owner,
                             std::size_t max_bytes, long long timeout_ms,
                             std::string &error) {
    (void)owner;
    buffered_stream *stream = static_cast<buffered_stream *>(data);
    if (!stream || stream->closed) {
        error = "stream is closed";
        return NULL;
    }
    if (stream->read_offset < stream->read_buffer.size()) {
        std::size_t available =
            stream->read_buffer.size() - stream->read_offset;
        std::size_t count = std::min(max_bytes, available);
        std::string out = stream->read_buffer.substr(stream->read_offset,
                                                      count);
        stream->read_offset += count;
        if (stream->read_offset == stream->read_buffer.size()) {
            stream->read_buffer.clear();
            stream->read_offset = 0;
        }
        return completed_io_task(newbytesval(std::move(out)));
    }
    if (stream->source_eof)
        return completed_io_task(newnull());
    if (!stream->source_ops->read_async) {
        error = "stream does not support async reads";
        return NULL;
    }
    return stream->source_ops->read_async(stream->source_data,
                                          stream->source_owner, max_bytes,
                                          timeout_ms, error);
}

value_t *buffered_write_async(void *data,
                              const std::shared_ptr<void> &owner,
                              const std::string &bytes, long long timeout_ms,
                              std::string &error) {
    (void)owner;
    buffered_stream *stream = static_cast<buffered_stream *>(data);
    if (!stream || stream->closed) {
        error = "stream is closed";
        return NULL;
    }
    if (!buffered_flush_write(stream, timeout_ms, error))
        return NULL;
    if (!stream->source_ops->write_async) {
        error = "stream does not support async writes";
        return NULL;
    }
    return stream->source_ops->write_async(stream->source_data,
                                           stream->source_owner, bytes,
                                           timeout_ms, error);
}

static const struct stream_ops buffered_stream_ops = {
    buffered_read,
    buffered_write,
    buffered_flush,
    buffered_close,
    buffered_eof,
    buffered_seekable,
    buffered_seek,
    buffered_tell,
    buffered_read_async,
    buffered_write_async,
};

static const struct native_type buffered_native_type = {
    "buffered_stream",
    describe_buffered,
    &buffered_stream_ops,
};

/* Core synchronous operations.  The generated *_task builtins call these
 * helpers inside a fiber, so the two forms share exactly the same semantics. */
value_t *do_read(const stream_view &stream, std::size_t max_bytes,
                 long long timeout_ms) {
    std::string out;
    std::string error;
    bool eof = false;
    if (!stream.ops->read(stream.data, max_bytes, timeout_ms, out, eof,
                          error)) {
        report_stream_error("std.io.read", error);
        return NULL;
    }
    if (eof)
        return newnull();
    return newbytesval(std::move(out));
}

value_t *do_write(const stream_view &stream, const std::string &data,
                  long long timeout_ms) {
    std::size_t written = 0;
    std::string error;
    if (!stream.ops->write(stream.data, data, timeout_ms, written, error)) {
        report_stream_error("std.io.write", error);
        return NULL;
    }
    return newintval((long long)written);
}

value_t *do_write_all(const stream_view &stream, const std::string &data,
                      long long timeout_ms) {
    std::size_t written = 0;
    std::string error;
    if (!write_all_data(stream, data, timeout_ms, written, error)) {
        report_stream_error("std.io.write_all", error);
        return NULL;
    }
    return newintval((long long)written);
}

value_t *do_flush(const stream_view &stream) {
    if (!stream.ops->flush) {
        raise_io_error("io.not_writable", "stream is not flushable");
        return NULL;
    }
    std::string error;
    if (!stream.ops->flush(stream.data, error)) {
        report_stream_error("std.io.flush", error);
        return NULL;
    }
    return newnull();
}

value_t *do_close(const stream_view &stream) {
    if (!stream.ops->close) {
        raise_io_error("io.closed", "stream is not closable");
        return NULL;
    }
    bool was_open = false;
    std::string error;
    if (!stream.ops->close(stream.data, was_open, error)) {
        report_stream_error("std.io.close", error);
        return NULL;
    }
    return newboolval(was_open);
}

value_t *do_eof(const stream_view &stream) {
    if (!stream.ops->eof) {
        raise_io_error("io.not_readable", "stream does not support eof");
        return NULL;
    }
    bool eof = false;
    std::string error;
    if (!stream.ops->eof(stream.data, eof, error)) {
        report_stream_error("std.io.eof", error);
        return NULL;
    }
    return newboolval(eof);
}

value_t *do_capability(const stream_view &stream, int functype) {
    bool result = false;
    if (functype == B_io_readable)
        result = stream.ops->read != NULL;
    else if (functype == B_io_writable)
        result = stream.ops->write != NULL;
    else
        result = stream.ops->seekable && stream.ops->seekable(stream.data);
    return newboolval(result);
}

value_t *do_seek(const stream_view &stream, long long offset, int whence) {
    if (!stream.ops->seek) {
        raise_io_error("io.not_seekable", "stream is not seekable");
        return NULL;
    }
    long long position = 0;
    std::string error;
    if (!stream.ops->seek(stream.data, offset, whence, position, error)) {
        report_stream_error("std.io.seek", error);
        return NULL;
    }
    return newintval(position);
}

value_t *do_tell(const stream_view &stream) {
    if (!stream.ops->tell) {
        raise_io_error("io.not_seekable", "stream is not seekable");
        return NULL;
    }
    long long position = 0;
    std::string error;
    if (!stream.ops->tell(stream.data, position, error)) {
        report_stream_error("std.io.tell", error);
        return NULL;
    }
    return newintval(position);
}

value_t *do_read_exact(const stream_view &stream, std::size_t wanted,
                       long long timeout_ms) {
    std::string out;
    out.reserve(wanted);
    while (out.size() < wanted) {
        std::size_t remaining = wanted - out.size();
        std::size_t request = std::min<std::size_t>(remaining, 64 * 1024);
        std::string chunk;
        std::string error;
        bool eof = false;
        if (!stream.ops->read(stream.data, request, timeout_ms, chunk, eof,
                              error)) {
            report_stream_error("std.io.read_exact", error);
            return NULL;
        }
        if (eof) {
            if (runtime_interrupted())
                return NULL;
            raise_io_error("io.unexpected_eof",
                           "unexpected EOF after " +
                               std::to_string(out.size()) + " of " +
                               std::to_string(wanted) + " bytes");
            return NULL;
        }
        if (chunk.empty()) {
            if (runtime_interrupted())
                return NULL;
            raise_io_error("io.unexpected_eof", "read returned no data");
            return NULL;
        }
        out += chunk;
    }
    return newbytesval(std::move(out));
}

value_t *do_read_all(const stream_view &stream, std::size_t limit,
                     long long timeout_ms) {
    std::string out;
    while (out.size() < limit) {
        std::size_t request =
            std::min<std::size_t>(limit - out.size(), 64 * 1024);
        std::string chunk;
        std::string error;
        bool eof = false;
        if (!stream.ops->read(stream.data, request, timeout_ms, chunk, eof,
                              error)) {
            report_stream_error("std.io.read_all", error);
            return NULL;
        }
        if (eof)
            break;
        if (chunk.empty()) {
            if (runtime_interrupted())
                return NULL;
            raise_io_error("io.error", "read returned no data");
            return NULL;
        }
        out += chunk;
    }
    return newbytesval(std::move(out));
}

value_t *do_read_line(const stream_view &stream, std::size_t limit,
                      long long timeout_ms) {
    std::string out;
    for (;;) {
        if (out.size() >= limit) {
            raise_io_error("io.error", "line exceeds limit");
            return NULL;
        }
        std::string chunk;
        std::string error;
        bool eof = false;
        if (!stream.ops->read(stream.data, 1, timeout_ms, chunk, eof, error)) {
            report_stream_error("std.io.read_line", error);
            return NULL;
        }
        if (eof) {
            if (out.empty())
                return newnull();
            break;
        }
        if (chunk.empty()) {
            if (runtime_interrupted())
                return NULL;
            raise_io_error("io.error", "read returned no data");
            return NULL;
        }
        char c = chunk[0];
        if (c == '\n')
            break;
        out += c;
    }
    if (!out.empty() && out.back() == '\r')
        out.pop_back();
    return newbytesval(std::move(out));
}

bool decode_io_text(const std::string &raw, const std::string &encoding,
                    const std::string &errors, value_t *&out) {
    std::string text;
    std::string error;
    if (!decode_text(raw, encoding, errors, text, error)) {
        raise_io_error("encoding.error", error.empty() ? "encoding failed" :
                                                        error);
        out = NULL;
        return false;
    }
    out = newstrval(text.c_str());
    return true;
}

value_t *do_read_text(const stream_view &stream, std::size_t max_bytes,
                      long long timeout_ms, const std::string &encoding,
                      const std::string &errors) {
    value_t *bytes = do_read(stream, max_bytes, timeout_ms);
    if (!bytes || bytes->type == T_null)
        return bytes;
    value_t *text = NULL;
    std::string raw = ((bytes_value_t *)bytes)->value;
    freeval(bytes);
    if (!decode_io_text(raw, encoding, errors, text))
        return NULL;
    return text;
}

value_t *do_read_line_text(const stream_view &stream, std::size_t limit,
                           long long timeout_ms,
                           const std::string &encoding,
                           const std::string &errors) {
    value_t *bytes = do_read_line(stream, limit, timeout_ms);
    if (!bytes || bytes->type == T_null)
        return bytes;
    value_t *text = NULL;
    std::string raw = ((bytes_value_t *)bytes)->value;
    freeval(bytes);
    if (!decode_io_text(raw, encoding, errors, text))
        return NULL;
    return text;
}

value_t *do_write_text(const stream_view &stream, const std::string &text,
                       long long timeout_ms, const std::string &encoding,
                       const std::string &errors) {
    std::string bytes;
    std::string error;
    if (!encode_text(text, encoding, errors, bytes, error)) {
        raise_io_error("encoding.error", error.empty() ? "encoding failed" :
                                                        error);
        return NULL;
    }
    return do_write_all(stream, bytes, timeout_ms);
}

value_t *do_copy(const stream_view &source, const stream_view &destination,
                 std::size_t limit, long long timeout_ms) {
    std::size_t total = 0;
    for (;;) {
        if (limit != 0 && total >= limit)
            break;
        std::size_t request = 64 * 1024;
        if (limit != 0)
            request = std::min(request, limit - total);
        std::string chunk;
        std::string error;
        bool eof = false;
        if (!source.ops->read(source.data, request, timeout_ms, chunk, eof,
                              error)) {
            report_stream_error("std.io.copy", error);
            return NULL;
        }
        if (eof)
            break;
        if (chunk.empty()) {
            if (runtime_interrupted())
                return NULL;
            raise_io_error("io.error", "read returned no data");
            return NULL;
        }
        std::size_t written = 0;
        std::string write_error;
        if (!write_all_data(destination, chunk, timeout_ms, written,
                            write_error)) {
            report_stream_error("std.io.copy", write_error);
            return NULL;
        }
        total += written;
    }
    return newintval((long long)total);
}

value_t *spawn_io_task(std::function<value_t *()> body) {
    task_ptr task = fiber_start_async(std::move(body));
    if (!task)
        return NULL;
    return new_task_value(std::move(task));
}

value_t *io_buffered(const std::vector<value_t *> &args) {
    if (args.size() < 1 || args.size() > 2) {
        yyerror("std.io.buffered expects 1 or 2 arguments");
        return NULL;
    }
    stream_view source;
    if (!get_stream(args[0], source, "std.io.buffered"))
        return NULL;
    value_t *options = NULL;
    if (!get_options_arg(args, 1, options, "std.io.buffered"))
        return NULL;
    std::size_t buffer_size = 0;
    if (!size_option(options, "size", 8192, false, buffer_size,
                     "std.io.buffered"))
        return NULL;

    std::shared_ptr<buffered_stream> stream =
        std::make_shared<buffered_stream>();
    stream->source = dupval(args[0]);
    stream->source_ops = source.ops;
    stream->source_data = source.data;
    stream->source_owner = source.owner;
    stream->buffer_size = buffer_size;
    return newuserdataval(&buffered_native_type, stream);
}

value_t *io_read(const std::vector<value_t *> &args) {
    if (args.size() < 2 || args.size() > 3) {
        yyerror("std.io.read expects 2 or 3 arguments");
        return NULL;
    }
    stream_view stream;
    if (!get_stream(args[0], stream, "std.io.read"))
        return NULL;
    std::size_t max_bytes = 0;
    if (!get_size(args[1], max_bytes, false, "std.io.read"))
        return NULL;
    value_t *options = NULL;
    if (!get_options_arg(args, 2, options, "std.io.read"))
        return NULL;
    long long timeout_ms = 0;
    if (!timeout_option(options, timeout_ms, "std.io.read"))
        return NULL;
    return do_read(stream, max_bytes, timeout_ms);
}

value_t *io_write(const std::vector<value_t *> &args) {
    if (args.size() < 2 || args.size() > 3) {
        yyerror("std.io.write expects 2 or 3 arguments");
        return NULL;
    }
    stream_view stream;
    if (!get_stream(args[0], stream, "std.io.write"))
        return NULL;
    std::string data;
    if (!get_bytes(args[1], data, "std.io.write"))
        return NULL;
    value_t *options = NULL;
    if (!get_options_arg(args, 2, options, "std.io.write"))
        return NULL;
    long long timeout_ms = 0;
    if (!timeout_option(options, timeout_ms, "std.io.write"))
        return NULL;
    return do_write(stream, data, timeout_ms);
}

value_t *io_write_all(const std::vector<value_t *> &args) {
    if (args.size() < 2 || args.size() > 3) {
        yyerror("std.io.write_all expects 2 or 3 arguments");
        return NULL;
    }
    stream_view stream;
    if (!get_stream(args[0], stream, "std.io.write_all"))
        return NULL;
    std::string data;
    if (!get_bytes(args[1], data, "std.io.write_all"))
        return NULL;
    value_t *options = NULL;
    if (!get_options_arg(args, 2, options, "std.io.write_all"))
        return NULL;
    long long timeout_ms = 0;
    if (!timeout_option(options, timeout_ms, "std.io.write_all"))
        return NULL;
    return do_write_all(stream, data, timeout_ms);
}

value_t *io_write_text(const std::vector<value_t *> &args) {
    if (args.size() < 2 || args.size() > 3) {
        yyerror("std.io.write_text expects 2 or 3 arguments");
        return NULL;
    }
    stream_view stream;
    if (!get_stream(args[0], stream, "std.io.write_text"))
        return NULL;
    std::string text;
    if (!get_text(args[1], text, "std.io.write_text"))
        return NULL;
    value_t *options = NULL;
    if (!get_options_arg(args, 2, options, "std.io.write_text"))
        return NULL;
    long long timeout_ms = 0;
    std::string encoding = "utf-8";
    std::string errors = "strict";
    if (!timeout_option(options, timeout_ms, "std.io.write_text") ||
        !option_string(options, "encoding", encoding, encoding,
                       "std.io.write_text") ||
        !errors_option(options, errors, "std.io.write_text"))
        return NULL;
    return do_write_text(stream, text, timeout_ms, encoding, errors);
}

value_t *io_flush(const std::vector<value_t *> &args) {
    if (args.size() != 1) {
        yyerror("std.io.flush expects 1 argument");
        return NULL;
    }
    stream_view stream;
    if (!get_stream(args[0], stream, "std.io.flush"))
        return NULL;
    return do_flush(stream);
}

value_t *io_close(const std::vector<value_t *> &args) {
    if (args.size() != 1) {
        yyerror("std.io.close expects 1 argument");
        return NULL;
    }
    stream_view stream;
    if (!get_stream(args[0], stream, "std.io.close"))
        return NULL;
    return do_close(stream);
}

value_t *io_eof(const std::vector<value_t *> &args) {
    if (args.size() != 1) {
        yyerror("std.io.eof expects 1 argument");
        return NULL;
    }
    stream_view stream;
    if (!get_stream(args[0], stream, "std.io.eof"))
        return NULL;
    return do_eof(stream);
}

value_t *io_capability(const std::vector<value_t *> &args, int functype) {
    const char *name =
        functype == B_io_readable ? "std.io.readable" :
        functype == B_io_writable ? "std.io.writable" :
        "std.io.seekable";
    if (args.size() != 1) {
        yyerror("%s expects 1 argument", name);
        return NULL;
    }
    stream_view stream;
    if (!get_stream(args[0], stream, name))
        return NULL;
    return do_capability(stream, functype);
}

value_t *io_seek(const std::vector<value_t *> &args) {
    if (args.size() < 2 || args.size() > 3) {
        yyerror("std.io.seek expects 2 or 3 arguments");
        return NULL;
    }
    stream_view stream;
    if (!get_stream(args[0], stream, "std.io.seek"))
        return NULL;
    if (args[1]->type != T_int) {
        yyerror("std.io.seek offset must be an integer");
        return NULL;
    }
    value_t *options = NULL;
    if (!get_options_arg(args, 2, options, "std.io.seek"))
        return NULL;
    int whence = 0;
    if (!whence_option(options, whence, "std.io.seek"))
        return NULL;
    return do_seek(stream, ((int_value_t *)args[1])->value, whence);
}

value_t *io_seek_whence(const std::vector<value_t *> &args) {
    if (args.size() != 1) {
        yyerror("std.io.seek_whence expects 1 argument");
        return NULL;
    }
    if (args[0]->type != T_string) {
        yyerror("std.io.seek_whence expects a string, got %s",
                typename_of(args[0]));
        return NULL;
    }
    std::string name = ((string_value_t *)args[0])->value;
    if (name == "set") name = "Set";
    else if (name == "current") name = "Current";
    else if (name == "end") name = "End";
    else {
        yyerror("std.io.seek_whence must be \"set\", \"current\", or \"end\"");
        return NULL;
    }
    value_t *result = builtin_enum_value("std.io", "SeekWhence", name.c_str());
    if (!result)
        yyerror("std.io.SeekWhence is not registered");
    return result;
}

value_t *io_tell(const std::vector<value_t *> &args) {
    if (args.size() != 1) {
        yyerror("std.io.tell expects 1 argument");
        return NULL;
    }
    stream_view stream;
    if (!get_stream(args[0], stream, "std.io.tell"))
        return NULL;
    return do_tell(stream);
}

value_t *io_read_exact(const std::vector<value_t *> &args) {
    if (args.size() < 2 || args.size() > 3) {
        yyerror("std.io.read_exact expects 2 or 3 arguments");
        return NULL;
    }
    stream_view stream;
    if (!get_stream(args[0], stream, "std.io.read_exact"))
        return NULL;
    std::size_t wanted = 0;
    if (!get_size(args[1], wanted, true, "std.io.read_exact"))
        return NULL;
    value_t *options = NULL;
    if (!get_options_arg(args, 2, options, "std.io.read_exact"))
        return NULL;
    long long timeout_ms = 0;
    if (!timeout_option(options, timeout_ms, "std.io.read_exact"))
        return NULL;
    return do_read_exact(stream, wanted, timeout_ms);
}

value_t *io_read_all(const std::vector<value_t *> &args) {
    if (args.size() < 1 || args.size() > 2) {
        yyerror("std.io.read_all expects 1 or 2 arguments");
        return NULL;
    }
    stream_view stream;
    if (!get_stream(args[0], stream, "std.io.read_all"))
        return NULL;
    value_t *options = NULL;
    if (!get_options_arg(args, 1, options, "std.io.read_all"))
        return NULL;
    std::size_t limit = 0;
    long long timeout_ms = 0;
    if (!size_option(options, "limit", 16 * 1024 * 1024, false, limit,
                     "std.io.read_all") ||
        !timeout_option(options, timeout_ms, "std.io.read_all"))
        return NULL;
    return do_read_all(stream, limit, timeout_ms);
}

value_t *io_read_line(const std::vector<value_t *> &args) {
    if (args.size() < 1 || args.size() > 2) {
        yyerror("std.io.read_line expects 1 or 2 arguments");
        return NULL;
    }
    stream_view stream;
    if (!get_stream(args[0], stream, "std.io.read_line"))
        return NULL;
    value_t *options = NULL;
    if (!get_options_arg(args, 1, options, "std.io.read_line"))
        return NULL;
    std::size_t limit = 0;
    long long timeout_ms = 0;
    if (!size_option(options, "limit", 4096, false, limit,
                     "std.io.read_line") ||
        !timeout_option(options, timeout_ms, "std.io.read_line"))
        return NULL;
    return do_read_line(stream, limit, timeout_ms);
}

value_t *io_read_text(const std::vector<value_t *> &args) {
    if (args.size() < 2 || args.size() > 3) {
        yyerror("std.io.read_text expects 2 or 3 arguments");
        return NULL;
    }
    stream_view stream;
    if (!get_stream(args[0], stream, "std.io.read_text"))
        return NULL;
    std::size_t max_bytes = 0;
    if (!get_size(args[1], max_bytes, false, "std.io.read_text"))
        return NULL;
    value_t *options = NULL;
    if (!get_options_arg(args, 2, options, "std.io.read_text"))
        return NULL;
    long long timeout_ms = 0;
    std::string encoding = "utf-8";
    std::string errors = "strict";
    if (!timeout_option(options, timeout_ms, "std.io.read_text") ||
        !option_string(options, "encoding", encoding, encoding,
                       "std.io.read_text") ||
        !errors_option(options, errors, "std.io.read_text"))
        return NULL;
    return do_read_text(stream, max_bytes, timeout_ms, encoding, errors);
}

value_t *io_read_line_text(const std::vector<value_t *> &args) {
    if (args.size() < 1 || args.size() > 2) {
        yyerror("std.io.read_line_text expects 1 or 2 arguments");
        return NULL;
    }
    stream_view stream;
    if (!get_stream(args[0], stream, "std.io.read_line_text"))
        return NULL;
    value_t *options = NULL;
    if (!get_options_arg(args, 1, options, "std.io.read_line_text"))
        return NULL;
    std::size_t limit = 0;
    long long timeout_ms = 0;
    std::string encoding = "utf-8";
    std::string errors = "strict";
    if (!size_option(options, "limit", 4096, false, limit,
                     "std.io.read_line_text") ||
        !timeout_option(options, timeout_ms, "std.io.read_line_text") ||
        !option_string(options, "encoding", encoding, encoding,
                       "std.io.read_line_text") ||
        !errors_option(options, errors, "std.io.read_line_text"))
        return NULL;
    return do_read_line_text(stream, limit, timeout_ms, encoding, errors);
}

value_t *io_copy(const std::vector<value_t *> &args) {
    if (args.size() < 2 || args.size() > 3) {
        yyerror("std.io.copy expects 2 or 3 arguments");
        return NULL;
    }
    stream_view source;
    stream_view destination;
    if (!get_stream(args[0], source, "std.io.copy source"))
        return NULL;
    if (!get_stream(args[1], destination, "std.io.copy destination"))
        return NULL;
    value_t *options = NULL;
    if (!get_options_arg(args, 2, options, "std.io.copy"))
        return NULL;
    std::size_t limit = 0;
    long long timeout_ms = 0;
    if (!size_option(options, "limit", 0, true, limit, "std.io.copy") ||
        !timeout_option(options, timeout_ms, "std.io.copy"))
        return NULL;
    return do_copy(source, destination, limit, timeout_ms);
}

value_t *io_read_async(const std::vector<value_t *> &args) {
    if (args.size() < 2 || args.size() > 3) {
        yyerror("std.io.read_async expects 2 or 3 arguments");
        return NULL;
    }
    stream_view stream;
    if (!get_stream(args[0], stream, "std.io.read_async"))
        return NULL;
    if (!stream.ops->read_async) {
        raise_io_error("io.async_unsupported",
                       "stream does not support async reads");
        return NULL;
    }
    std::size_t max_bytes = 0;
    if (!get_size(args[1], max_bytes, false, "std.io.read_async"))
        return NULL;
    value_t *options = NULL;
    if (!get_options_arg(args, 2, options, "std.io.read_async"))
        return NULL;
    long long timeout_ms = 0;
    if (!timeout_option(options, timeout_ms, "std.io.read_async"))
        return NULL;

    std::string error;
    value_t *task = stream.ops->read_async(stream.data, stream.owner,
                                           max_bytes, timeout_ms, error);
    if (!task && !error.empty())
        report_stream_error("std.io.read_async", error);
    return task;
}

value_t *io_write_async(const std::vector<value_t *> &args) {
    if (args.size() < 2 || args.size() > 3) {
        yyerror("std.io.write_async expects 2 or 3 arguments");
        return NULL;
    }
    stream_view stream;
    if (!get_stream(args[0], stream, "std.io.write_async"))
        return NULL;
    if (!stream.ops->write_async) {
        raise_io_error("io.async_unsupported",
                       "stream does not support async writes");
        return NULL;
    }
    std::string data;
    if (!get_bytes(args[1], data, "std.io.write_async"))
        return NULL;
    value_t *options = NULL;
    if (!get_options_arg(args, 2, options, "std.io.write_async"))
        return NULL;
    long long timeout_ms = 0;
    if (!timeout_option(options, timeout_ms, "std.io.write_async"))
        return NULL;

    std::string error;
    value_t *task = stream.ops->write_async(stream.data, stream.owner, data,
                                            timeout_ms, error);
    if (!task && !error.empty())
        report_stream_error("std.io.write_async", error);
    return task;
}

value_t *io_read_exact_async(const std::vector<value_t *> &args) {
    if (args.size() < 2 || args.size() > 3) {
        yyerror("std.io.read_exact_async expects 2 or 3 arguments");
        return NULL;
    }
    stream_view stream;
    if (!get_stream(args[0], stream, "std.io.read_exact_async"))
        return NULL;
    std::size_t wanted = 0;
    if (!get_size(args[1], wanted, true, "std.io.read_exact_async"))
        return NULL;
    value_t *options = NULL;
    if (!get_options_arg(args, 2, options, "std.io.read_exact_async"))
        return NULL;
    long long timeout_ms = 0;
    if (!timeout_option(options, timeout_ms, "std.io.read_exact_async"))
        return NULL;
    return spawn_io_task([stream, wanted, timeout_ms]() -> value_t * {
        return do_read_exact(stream, wanted, timeout_ms);
    });
}

value_t *io_read_all_async(const std::vector<value_t *> &args) {
    if (args.size() < 1 || args.size() > 2) {
        yyerror("std.io.read_all_async expects 1 or 2 arguments");
        return NULL;
    }
    stream_view stream;
    if (!get_stream(args[0], stream, "std.io.read_all_async"))
        return NULL;
    value_t *options = NULL;
    if (!get_options_arg(args, 1, options, "std.io.read_all_async"))
        return NULL;
    std::size_t limit = 0;
    long long timeout_ms = 0;
    if (!size_option(options, "limit", 16 * 1024 * 1024, false, limit,
                     "std.io.read_all_async") ||
        !timeout_option(options, timeout_ms, "std.io.read_all_async"))
        return NULL;
    return spawn_io_task([stream, limit, timeout_ms]() -> value_t * {
        return do_read_all(stream, limit, timeout_ms);
    });
}

value_t *io_read_line_async(const std::vector<value_t *> &args) {
    if (args.size() < 1 || args.size() > 2) {
        yyerror("std.io.read_line_async expects 1 or 2 arguments");
        return NULL;
    }
    stream_view stream;
    if (!get_stream(args[0], stream, "std.io.read_line_async"))
        return NULL;
    value_t *options = NULL;
    if (!get_options_arg(args, 1, options, "std.io.read_line_async"))
        return NULL;
    std::size_t limit = 0;
    long long timeout_ms = 0;
    if (!size_option(options, "limit", 4096, false, limit,
                     "std.io.read_line_async") ||
        !timeout_option(options, timeout_ms, "std.io.read_line_async"))
        return NULL;
    return spawn_io_task([stream, limit, timeout_ms]() -> value_t * {
        return do_read_line(stream, limit, timeout_ms);
    });
}

value_t *io_read_text_async(const std::vector<value_t *> &args) {
    if (args.size() < 2 || args.size() > 3) {
        yyerror("std.io.read_text_async expects 2 or 3 arguments");
        return NULL;
    }
    stream_view stream;
    if (!get_stream(args[0], stream, "std.io.read_text_async"))
        return NULL;
    std::size_t max_bytes = 0;
    if (!get_size(args[1], max_bytes, false, "std.io.read_text_async"))
        return NULL;
    value_t *options = NULL;
    if (!get_options_arg(args, 2, options, "std.io.read_text_async"))
        return NULL;
    long long timeout_ms = 0;
    std::string encoding = "utf-8";
    std::string errors = "strict";
    if (!timeout_option(options, timeout_ms, "std.io.read_text_async") ||
        !option_string(options, "encoding", encoding, encoding,
                       "std.io.read_text_async") ||
        !errors_option(options, errors, "std.io.read_text_async"))
        return NULL;
    return spawn_io_task(
        [stream, max_bytes, timeout_ms, encoding, errors]() -> value_t * {
            return do_read_text(stream, max_bytes, timeout_ms, encoding,
                                errors);
        });
}

value_t *io_read_line_text_async(const std::vector<value_t *> &args) {
    if (args.size() < 1 || args.size() > 2) {
        yyerror("std.io.read_line_text_async expects 1 or 2 arguments");
        return NULL;
    }
    stream_view stream;
    if (!get_stream(args[0], stream, "std.io.read_line_text_async"))
        return NULL;
    value_t *options = NULL;
    if (!get_options_arg(args, 1, options, "std.io.read_line_text_async"))
        return NULL;
    std::size_t limit = 0;
    long long timeout_ms = 0;
    std::string encoding = "utf-8";
    std::string errors = "strict";
    if (!size_option(options, "limit", 4096, false, limit,
                     "std.io.read_line_text_async") ||
        !timeout_option(options, timeout_ms, "std.io.read_line_text_async") ||
        !option_string(options, "encoding", encoding, encoding,
                       "std.io.read_line_text_async") ||
        !errors_option(options, errors, "std.io.read_line_text_async"))
        return NULL;
    return spawn_io_task(
        [stream, limit, timeout_ms, encoding, errors]() -> value_t * {
            return do_read_line_text(stream, limit, timeout_ms, encoding,
                                     errors);
        });
}

value_t *io_write_all_async(const std::vector<value_t *> &args) {
    if (args.size() < 2 || args.size() > 3) {
        yyerror("std.io.write_all_async expects 2 or 3 arguments");
        return NULL;
    }
    stream_view stream;
    if (!get_stream(args[0], stream, "std.io.write_all_async"))
        return NULL;
    std::string data;
    if (!get_bytes(args[1], data, "std.io.write_all_async"))
        return NULL;
    value_t *options = NULL;
    if (!get_options_arg(args, 2, options, "std.io.write_all_async"))
        return NULL;
    long long timeout_ms = 0;
    if (!timeout_option(options, timeout_ms, "std.io.write_all_async"))
        return NULL;
    return spawn_io_task([stream, data, timeout_ms]() -> value_t * {
        return do_write_all(stream, data, timeout_ms);
    });
}

value_t *io_write_text_async(const std::vector<value_t *> &args) {
    if (args.size() < 2 || args.size() > 3) {
        yyerror("std.io.write_text_async expects 2 or 3 arguments");
        return NULL;
    }
    stream_view stream;
    if (!get_stream(args[0], stream, "std.io.write_text_async"))
        return NULL;
    std::string text;
    if (!get_text(args[1], text, "std.io.write_text_async"))
        return NULL;
    value_t *options = NULL;
    if (!get_options_arg(args, 2, options, "std.io.write_text_async"))
        return NULL;
    long long timeout_ms = 0;
    std::string encoding = "utf-8";
    std::string errors = "strict";
    if (!timeout_option(options, timeout_ms, "std.io.write_text_async") ||
        !option_string(options, "encoding", encoding, encoding,
                       "std.io.write_text_async") ||
        !errors_option(options, errors, "std.io.write_text_async"))
        return NULL;
    return spawn_io_task(
        [stream, text, timeout_ms, encoding, errors]() -> value_t * {
            return do_write_text(stream, text, timeout_ms, encoding, errors);
        });
}

value_t *io_copy_async(const std::vector<value_t *> &args) {
    if (args.size() < 2 || args.size() > 3) {
        yyerror("std.io.copy_async expects 2 or 3 arguments");
        return NULL;
    }
    stream_view source;
    stream_view destination;
    if (!get_stream(args[0], source, "std.io.copy_async source"))
        return NULL;
    if (!get_stream(args[1], destination, "std.io.copy_async destination"))
        return NULL;
    value_t *options = NULL;
    if (!get_options_arg(args, 2, options, "std.io.copy_async"))
        return NULL;
    std::size_t limit = 0;
    long long timeout_ms = 0;
    if (!size_option(options, "limit", 0, true, limit, "std.io.copy_async") ||
        !timeout_option(options, timeout_ms, "std.io.copy_async"))
        return NULL;
    return spawn_io_task(
        [source, destination, limit, timeout_ms]() -> value_t * {
            return do_copy(source, destination, limit, timeout_ms);
        });
}

value_t *io_flush_async(const std::vector<value_t *> &args) {
    if (args.size() < 1 || args.size() > 2) {
        yyerror("std.io.flush_async expects 1 or 2 arguments");
        return NULL;
    }
    stream_view stream;
    if (!get_stream(args[0], stream, "std.io.flush_async"))
        return NULL;
    value_t *options = NULL;
    if (!get_options_arg(args, 1, options, "std.io.flush_async"))
        return NULL;
    long long timeout_ms = 0;
    if (!timeout_option(options, timeout_ms, "std.io.flush_async"))
        return NULL;
    return spawn_io_task([stream]() -> value_t * { return do_flush(stream); });
}

value_t *io_close_async(const std::vector<value_t *> &args) {
    if (args.size() < 1 || args.size() > 2) {
        yyerror("std.io.close_async expects 1 or 2 arguments");
        return NULL;
    }
    stream_view stream;
    if (!get_stream(args[0], stream, "std.io.close_async"))
        return NULL;
    value_t *options = NULL;
    if (!get_options_arg(args, 1, options, "std.io.close_async"))
        return NULL;
    long long timeout_ms = 0;
    if (!timeout_option(options, timeout_ms, "std.io.close_async"))
        return NULL;
    return spawn_io_task([stream]() -> value_t * { return do_close(stream); });
}

/* Standard streams share the generic std.io task API.  The runtime layer
 * exposes the stream ops but not the event loop, so the async slots are
 * installed here, where task / uv integration lives. */
struct stdio_async_op : ski_async::state {
    uv_fs_t request = {};
    std::shared_ptr<void> owner;
    stdio_resource *resource = NULL;
    std::string buffer;
};

/* uv_fs_* works for redirected standard streams (pipes / regular files).
 * Interactive terminals need uv_tty_t, so fail explicitly instead of
 * silently downgrading the task to a synchronous read. */
bool stdio_async_supported(const stdio_resource *resource) {
    if (!resource)
        return false;
    if (resource->name == "stdin")
        return !platform_stdin_is_tty();
    return !platform_stdout_is_tty();
}

void finish_stdio_async(stdio_async_op *op) {
    if (op->resource)
        op->resource->async_pending = false;
    uv_fs_req_cleanup(&op->request);
}

void on_stdio_read_async(uv_fs_t *request) {
    stdio_async_op *op = static_cast<stdio_async_op *>(request->data);
    if (!op)
        return;
    if (op->finished) {
        finish_stdio_async(op);
        delete op;
        return;
    }
    ssize_t result = request->result;
    if (result > 0) {
        op->buffer.resize((std::size_t)result);
        if (op->resource)
            op->resource->eof = false;
        finish_stdio_async(op);
        ski_async::async_complete(op, newbytesval(std::move(op->buffer)));
        return;
    }
    if (result == 0) {
        if (op->resource)
            op->resource->eof = true;
        finish_stdio_async(op);
        ski_async::async_complete(op, newnull());
        return;
    }
    std::string error = std::string("read_async: ") + uv_strerror((int)result);
    finish_stdio_async(op);
    ski_async::async_fail(op, error);
}

void on_stdio_write_async(uv_fs_t *request) {
    stdio_async_op *op = static_cast<stdio_async_op *>(request->data);
    if (!op)
        return;
    if (op->finished) {
        finish_stdio_async(op);
        delete op;
        return;
    }
    ssize_t result = request->result;
    if (result >= 0) {
        if (op->resource)
            op->resource->eof = false;
        if (op->resource && op->resource->file == stdout)
            note_stdout_bytes(op->buffer.data(), (std::size_t)result);
        finish_stdio_async(op);
        ski_async::async_complete(op, newintval((long long)result));
        return;
    }
    std::string error = std::string("write_async: ") + uv_strerror((int)result);
    finish_stdio_async(op);
    ski_async::async_fail(op, error);
}

value_t *stdio_read_async(void *data, const std::shared_ptr<void> &owner,
                          std::size_t max_bytes, long long timeout_ms,
                          std::string &error) {
    stdio_resource *resource = static_cast<stdio_resource *>(data);
    if (!resource || !resource->open || !resource->readable) {
        error = "stream is not readable";
        return NULL;
    }
    if (!stdio_async_supported(resource)) {
        error = "async unsupported on standard stream";
        return NULL;
    }
    if (resource->async_pending) {
        error = "stream has a pending async operation";
        return NULL;
    }
    if (max_bytes == 0 ||
        max_bytes > (std::size_t)std::numeric_limits<unsigned int>::max()) {
        error = "read_async size is too large";
        return NULL;
    }

    stdio_async_op *op = new stdio_async_op;
    task_ptr task;
    if (!ski_async::prepare_async(
            op, task, timeout_ms,
            ski_async::async_timeout_error("read_async", timeout_ms))) {
        delete op;
        error = "read_async: cannot initialize event loop";
        return NULL;
    }
    op->owner = owner;
    op->resource = resource;
    op->buffer.resize(max_bytes);
    op->callback_after_cancel = true;
    op->cancel_operation = [op] {
        int rc = uv_cancel((uv_req_t *)&op->request);
        if (rc == 0 && op->resource)
            op->resource->async_pending = false;
    };
    op->request.data = op;
    resource->async_pending = true;

    uv_buf_t buffer =
        uv_buf_init(op->buffer.data(), (unsigned int)op->buffer.size());
    int rc = uv_fs_read(event_loop_handle(), &op->request,
                        fileno(resource->file), &buffer, 1, -1,
                        on_stdio_read_async);
    if (rc < 0) {
        resource->async_pending = false;
        ski_async::async_fail(op,
                                std::string("read_async: ") + uv_strerror(rc));
    }
    return new_task_value(std::move(task));
}

value_t *stdio_write_async(void *data, const std::shared_ptr<void> &owner,
                           const std::string &bytes, long long timeout_ms,
                           std::string &error) {
    stdio_resource *resource = static_cast<stdio_resource *>(data);
    if (!resource || !resource->open || !resource->writable) {
        error = "stream is not writable";
        return NULL;
    }
    if (!stdio_async_supported(resource)) {
        error = "async unsupported on standard stream";
        return NULL;
    }
    if (resource->async_pending) {
        error = "stream has a pending async operation";
        return NULL;
    }
    if (bytes.empty()) {
        task_ptr task = task_create();
        task_complete(task, newintval(0));
        return new_task_value(std::move(task));
    }
    if (bytes.size() >
        (std::size_t)std::numeric_limits<unsigned int>::max()) {
        error = "write_async data is too large";
        return NULL;
    }

    stdio_async_op *op = new stdio_async_op;
    task_ptr task;
    if (!ski_async::prepare_async(
            op, task, timeout_ms,
            ski_async::async_timeout_error("write_async", timeout_ms))) {
        delete op;
        error = "write_async: cannot initialize event loop";
        return NULL;
    }
    op->owner = owner;
    op->resource = resource;
    op->buffer = bytes;
    op->callback_after_cancel = true;
    op->cancel_operation = [op] {
        int rc = uv_cancel((uv_req_t *)&op->request);
        if (rc == 0 && op->resource)
            op->resource->async_pending = false;
    };
    op->request.data = op;
    resource->async_pending = true;

    uv_buf_t buffer =
        uv_buf_init(op->buffer.data(), (unsigned int)op->buffer.size());
    int rc = uv_fs_write(event_loop_handle(), &op->request,
                         fileno(resource->file), &buffer, 1, -1,
                         on_stdio_write_async);
    if (rc < 0) {
        resource->async_pending = false;
        ski_async::async_fail(op,
                                std::string("write_async: ") + uv_strerror(rc));
    }
    return new_task_value(std::move(task));
}

[[maybe_unused]] static const bool g_stdio_async_installed = [] {
    kStdioOps.read_async = stdio_read_async;
    kStdioOps.write_async = stdio_write_async;
    return true;
}();

} // namespace

bool stream_fd_ready(std::intptr_t fd, bool &readable, bool &writable,
                     bool &closed, std::string &error) {
    return io_stream_fd_ready(fd, readable, writable, closed, error);
}

struct value_t *call_io_builtin(
    int functype, const std::vector<struct value_t *> &args) {
    switch (functype) {
        case B_io_read:
            return io_read(args);
        case B_io_write:
            return io_write(args);
        case B_io_write_all:
            return io_write_all(args);
        case B_io_write_text:
            return io_write_text(args);
        case B_io_flush:
            return io_flush(args);
        case B_io_close:
            return io_close(args);
        case B_io_eof:
            return io_eof(args);
        case B_io_readable:
        case B_io_writable:
        case B_io_seekable:
            return io_capability(args, functype);
        case B_io_seek:
            return io_seek(args);
        case B_io_seek_whence:
            return io_seek_whence(args);
        case B_io_tell:
            return io_tell(args);
        case B_io_read_exact:
            return io_read_exact(args);
        case B_io_read_all:
            return io_read_all(args);
        case B_io_read_line:
            return io_read_line(args);
        case B_io_read_text:
            return io_read_text(args);
        case B_io_read_line_text:
            return io_read_line_text(args);
        case B_io_copy:
            return io_copy(args);
        case B_io_buffered:
            return io_buffered(args);
        case B_io_select:
            return io_select(args);
        case B_io_read_async:
            return io_read_async(args);
        case B_io_read_exact_async:
            return io_read_exact_async(args);
        case B_io_read_all_async:
            return io_read_all_async(args);
        case B_io_read_line_async:
            return io_read_line_async(args);
        case B_io_read_text_async:
            return io_read_text_async(args);
        case B_io_read_line_text_async:
            return io_read_line_text_async(args);
        case B_io_write_async:
            return io_write_async(args);
        case B_io_write_all_async:
            return io_write_all_async(args);
        case B_io_write_text_async:
            return io_write_text_async(args);
        case B_io_copy_async:
            return io_copy_async(args);
        case B_io_flush_async:
            return io_flush_async(args);
        case B_io_close_async:
            return io_close_async(args);
        default:
            yyerror("unknown io function");
            return NULL;
    }
}
